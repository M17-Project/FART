/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-keygen: make and show the Ed25519 key pair of a FART station.
 * See include/fart/crypto.h for the file formats.
 */
#include <ctype.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fart/crypto.h"

static void usage(FILE *f)
{
    fprintf(f,
"usage: fart-keygen -c CALLSIGN -o KEYFILE [--seed HEX]\n"
"       fart-keygen -p KEYFILE [-c CALLSIGN]\n"
"       fart-keygen --bench N [--len BYTES]\n"
"\n"
"  -c, --callsign CALL  callsign of the station that owns the key\n"
"  -o, --out KEYFILE    make a new key pair: write the secret key (32\n"
"                       bytes, mode 0600) to KEYFILE and the public line\n"
"                       'CALLSIGN PUBKEY' for the known-keys files of the\n"
"                       other stations to KEYFILE.pub. An existing file\n"
"                       is never replaced.\n"
"  -p, --pub KEYFILE    print the public line of an existing secret key\n"
"      --seed HEX       use this 32-byte seed (64 hex digits) in place of\n"
"                       random bytes. For tests only: the seed is the key.\n"
"      --bench N        time N signatures and N checks of a message of\n"
"                       BYTES bytes (default 104, the signed bytes of a\n"
"                       BEACON) and print the time of one of each\n"
"  -h, --help           this text\n"
"\n"
"The secret key never leaves the station. Give the public line to the\n"
"operator of the hotspot and to the stations that verify your frames.\n"
"A signature proves the sender of a control frame. It does not hide\n"
"anything: FART does not encrypt.\n");
}

static double now_s(clockid_t id)
{
    struct timespec ts;

    clock_gettime(id, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

/* Time of one signature and of one check, as the daemon does them. */
static int bench(long n, size_t len)
{
    static const uint8_t seed[FART_SEED_LEN] = { 1, 2, 3 };
    uint8_t msg[2048], sig[FART_SIG_LEN];
    struct fart_keypair kp;
    double w0, c0, ws, cs, wv, cv;
    int bad = 0;

    if (n < 1 || len < 1 || len > sizeof(msg))
        return 2;
    for (size_t i = 0; i < len; i++)
        msg[i] = (uint8_t)(i * 7u + 1u);
    fart_key_from_seed(&kp, seed);
    w0 = now_s(CLOCK_MONOTONIC);
    c0 = now_s(CLOCK_PROCESS_CPUTIME_ID);
    for (long i = 0; i < n; i++) {
        msg[0] = (uint8_t)i;
        fart_sign(&kp, msg, len, sig);
    }
    ws = now_s(CLOCK_MONOTONIC) - w0;
    cs = now_s(CLOCK_PROCESS_CPUTIME_ID) - c0;
    w0 = now_s(CLOCK_MONOTONIC);
    c0 = now_s(CLOCK_PROCESS_CPUTIME_ID);
    for (long i = 0; i < n; i++)
        bad |= fart_verify(kp.pub, msg, len, sig);
    wv = now_s(CLOCK_MONOTONIC) - w0;
    cv = now_s(CLOCK_PROCESS_CPUTIME_ID) - c0;
    printf("bench.n=%ld\nbench.len=%zu\n", n, len);
    printf("bench.sign_ms=%.3f\nbench.sign_cpu_ms=%.3f\n",
           1e3 * ws / (double)n, 1e3 * cs / (double)n);
    printf("bench.verify_ms=%.3f\nbench.verify_cpu_ms=%.3f\n",
           1e3 * wv / (double)n, 1e3 * cv / (double)n);
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "callsign", required_argument, NULL, 'c' },
        { "out", required_argument, NULL, 'o' },
        { "pub", required_argument, NULL, 'p' },
        { "seed", required_argument, NULL, 1000 },
        { "bench", required_argument, NULL, 1001 },
        { "len", required_argument, NULL, 1002 },
        { "help", no_argument, NULL, 'h' },
        { 0, 0, 0, 0 },
    };
    const char *callsign = NULL, *out = NULL, *pub = NULL, *seedhex = NULL;
    char hex[2 * FART_PUBKEY_LEN + 1], id[2 * FART_KEYID_LEN + 1], err[256];
    char fp[FART_FP_TEXT_LEN];
    struct fart_keypair kp;
    long bench_n = 0, bench_len = 104;
    int c;

    while ((c = getopt_long(argc, argv, "c:o:p:h", opts, NULL)) != -1) {
        switch (c) {
        case 'c': callsign = optarg; break;
        case 'o': out = optarg; break;
        case 'p': pub = optarg; break;
        case 1000: seedhex = optarg; break;
        case 1001: bench_n = atol(optarg); break;
        case 1002: bench_len = atol(optarg); break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (bench_n > 0 && optind == argc && !out && !pub && bench_len > 0)
        return bench(bench_n, (size_t)bench_len);
    if (optind < argc || (!out && !pub) || (out && pub) || (out && !callsign) ||
        (pub && seedhex)) {
        usage(stderr);
        return 2;
    }
    if (pub) {
        if (fart_key_load(&kp, pub, err, sizeof(err)) != 0) {
            fprintf(stderr, "fart-keygen: %s\n", err);
            return 1;
        }
    } else {
        if (seedhex) {
            uint8_t seed[FART_SEED_LEN];
            if (fart_hex_decode(seedhex, seed, sizeof(seed)) != 0) {
                fprintf(stderr, "fart-keygen: --seed needs 64 hex digits\n");
                return 2;
            }
            fart_key_from_seed(&kp, seed);
        } else if (fart_key_generate(&kp) != 0) {
            fprintf(stderr, "fart-keygen: no random bytes from the system\n");
            return 1;
        }
        if (fart_key_save(&kp, out, callsign, err, sizeof(err)) != 0) {
            fprintf(stderr, "fart-keygen: %s\n", err);
            fart_key_wipe(&kp);
            return 1;
        }
    }
    fart_hex_encode(kp.pub, FART_PUBKEY_LEN, hex);
    fart_hex_encode(kp.pub, FART_KEYID_LEN, id);
    fart_key_fingerprint(kp.pub, fp);
    fart_key_wipe(&kp);
    if (out)
        fprintf(stderr, "secret key: %s\npublic key: %s.pub (key ID %s)\n",
                out, out, id);
    /* what two operators compare over another channel */
    fprintf(stderr, "fingerprint: %s\n", fp);
    /* the callsign as fart_key_save() writes it: upper case */
    for (const char *p = callsign ? callsign : "CALLSIGN"; *p; p++)
        putchar(toupper((unsigned char)*p));
    printf(" %s\n", hex);
    return 0;
}
