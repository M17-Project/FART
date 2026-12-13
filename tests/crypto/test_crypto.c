/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Signature wrapper: Ed25519 test vectors of RFC 8032 section 7.1
 * (TEST 1, 2 and 3), tamper checks, key files, known-keys parser.
 */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fart/crypto.h"
#include "test_util.h"

struct vector {
    const char *seed, *pub, *msg, *sig;
};

/* RFC 8032, section 7.1 "Test Vectors for Ed25519". */
static const struct vector rfc8032[] = {
    { "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
      "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
      "",
      "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
      "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b" },
    { "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
      "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
      "72",
      "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
      "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00" },
    { "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
      "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
      "af82",
      "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
      "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a" },
};

static void test_rfc8032_vectors(void)
{
    for (size_t i = 0; i < sizeof(rfc8032) / sizeof(rfc8032[0]); i++) {
        const struct vector *v = &rfc8032[i];
        uint8_t seed[32], pub[32], sig[64], want[64], msg[8];
        size_t mlen = strlen(v->msg) / 2;
        struct fart_keypair kp;

        CHECK_EQ(fart_hex_decode(v->seed, seed, 32), 0);
        CHECK_EQ(fart_hex_decode(v->pub, pub, 32), 0);
        CHECK_EQ(fart_hex_decode(v->sig, want, 64), 0);
        CHECK_EQ(fart_hex_decode(v->msg, msg, mlen), 0);
        fart_key_from_seed(&kp, seed);
        CHECK(memcmp(kp.pub, pub, 32) == 0);
        CHECK(memcmp(kp.seed, seed, 32) == 0);
        fart_sign(&kp, msg, mlen, sig);
        CHECK(memcmp(sig, want, 64) == 0);
        CHECK_EQ(fart_verify(pub, msg, mlen, want), 0);
    }
}

static void test_tamper(void)
{
    uint8_t seed[32], sig[64], msg[40], id[FART_KEYID_LEN];
    struct fart_keypair kp, other;

    fart_hex_decode(rfc8032[0].seed, seed, 32);
    fart_key_from_seed(&kp, seed);
    fart_hex_decode(rfc8032[1].seed, seed, 32);
    fart_key_from_seed(&other, seed);
    for (size_t i = 0; i < sizeof(msg); i++)
        msg[i] = (uint8_t)(i * 5 + 1);
    fart_sign(&kp, msg, sizeof(msg), sig);
    CHECK_EQ(fart_verify(kp.pub, msg, sizeof(msg), sig), 0);
    /* each single-bit change of the message or the signature fails */
    for (size_t i = 0; i < sizeof(msg); i++) {
        msg[i] ^= 0x10;
        CHECK_EQ(fart_verify(kp.pub, msg, sizeof(msg), sig), -1);
        msg[i] ^= 0x10;
    }
    for (size_t i = 0; i < sizeof(sig); i++) {
        sig[i] ^= 0x01;
        CHECK_EQ(fart_verify(kp.pub, msg, sizeof(msg), sig), -1);
        sig[i] ^= 0x01;
    }
    CHECK_EQ(fart_verify(kp.pub, msg, sizeof(msg) - 1, sig), -1);
    CHECK_EQ(fart_verify(other.pub, msg, sizeof(msg), sig), -1);
    CHECK_EQ(fart_verify(kp.pub, msg, sizeof(msg), sig), 0);
    fart_key_id(kp.pub, id);
    CHECK(memcmp(id, kp.pub, FART_KEYID_LEN) == 0);
    fart_key_wipe(&kp);
    for (size_t i = 0; i < sizeof(kp.secret); i++)
        CHECK_EQ(kp.secret[i], 0);
}

static void test_random(void)
{
    uint8_t a[32], b[32];
    struct fart_keypair k1, k2;

    CHECK_EQ(fart_random(a, sizeof(a)), 0);
    CHECK_EQ(fart_random(b, sizeof(b)), 0);
    CHECK(memcmp(a, b, sizeof(a)) != 0);
    CHECK_EQ(fart_key_generate(&k1), 0);
    CHECK_EQ(fart_key_generate(&k2), 0);
    CHECK(memcmp(k1.pub, k2.pub, 32) != 0);
}

static void test_key_files(void)
{
    char dir[] = "/tmp/fart-crypto-XXXXXX", path[128], pubpath[140], err[256];
    char line[256], hex[65];
    uint8_t seed[32];
    struct fart_keypair kp, back;
    struct fart_keydb db;
    struct stat sb;
    FILE *f;

    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/station.key", dir);
    snprintf(pubpath, sizeof(pubpath), "%s.pub", path);
    fart_hex_decode(rfc8032[2].seed, seed, 32);
    fart_key_from_seed(&kp, seed);

    CHECK_EQ(fart_key_save(&kp, path, "ab1cde-7", err, sizeof(err)), 0);
    CHECK_EQ(stat(path, &sb), 0);
    CHECK_EQ(sb.st_mode & 0777, 0600);
    CHECK_EQ(sb.st_size, 32);
    /* an existing key is never replaced */
    CHECK_EQ(fart_key_save(&kp, path, "AB1CDE-7", err, sizeof(err)), -1);
    CHECK_EQ(fart_key_load(&back, path, err, sizeof(err)), 0);
    CHECK(memcmp(back.pub, kp.pub, 32) == 0);
    CHECK(memcmp(back.secret, kp.secret, 64) == 0);

    /* the public file is one line of a known-keys file */
    f = fopen(pubpath, "r");
    CHECK(f != NULL);
    if (f) {
        CHECK(fgets(line, sizeof(line), f) != NULL);
        fclose(f);
        fart_hex_encode(kp.pub, 32, hex);
        CHECK(strncmp(line, "AB1CDE-7 ", 9) == 0);
        CHECK(strncmp(line + 9, hex, 64) == 0);
        fart_keydb_init(&db);
        CHECK_EQ(fart_keydb_load(&db, pubpath, err, sizeof(err)), 0);
        CHECK_EQ(db.n, 1);
        fart_keydb_free(&db);
    }

    /* a secret key that others can read is refused */
    CHECK_EQ(chmod(path, 0640), 0);
    CHECK_EQ(fart_key_load(&back, path, err, sizeof(err)), -1);
    CHECK(strstr(err, "chmod 600") != NULL);
    /* a file of the wrong size is refused */
    CHECK_EQ(chmod(path, 0600), 0);
    f = fopen(path, "a");
    if (f) {
        fputc('x', f);
        fclose(f);
    }
    CHECK_EQ(fart_key_load(&back, path, err, sizeof(err)), -1);
    CHECK_EQ(fart_key_load(&back, "/nonexistent/key", err, sizeof(err)), -1);
    CHECK_EQ(fart_key_save(&kp, "/nonexistent/key", "N0CALL", err,
                           sizeof(err)), -1);
    snprintf(line, sizeof(line), "%s/x.key", dir);
    CHECK_EQ(fart_key_save(&kp, line, "bad call", err, sizeof(err)), -1);
    unlink(path);
    unlink(pubpath);
    rmdir(dir);
}

static void test_keydb(void)
{
    struct fart_keydb db;
    const struct fart_known_key *k;
    uint8_t pub[32], id[FART_KEYID_LEN];
    char err[128], line[256];

    fart_keydb_init(&db);
    CHECK_EQ(fart_keydb_parse_line(&db, "", err, sizeof(err)), 0);
    CHECK_EQ(fart_keydb_parse_line(&db, "  # only a comment\n", err,
                                   sizeof(err)), 0);
    snprintf(line, sizeof(line), "n0call %s hotspot  # the club hotspot\n",
             rfc8032[0].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), 0);
    snprintf(line, sizeof(line), "AB1CDE/P\t%s\n", rfc8032[1].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), 0);
    snprintf(line, sizeof(line), "AB1CDE/P %s deny\n", rfc8032[2].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), 0);
    CHECK_EQ(db.n, 3);

    /* errors: the key twice, bad hex, short key, bad flag, bad callsign */
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), -1);
    CHECK_EQ(fart_keydb_parse_line(&db, "N0CALL zz", err, sizeof(err)), -1);
    CHECK_EQ(fart_keydb_parse_line(&db, "N0CALL d75a98", err, sizeof(err)), -1);
    CHECK_EQ(fart_keydb_parse_line(&db, "N0CALL", err, sizeof(err)), -1);
    snprintf(line, sizeof(line), "N0CALL %.62sff admin\n", rfc8032[1].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), -1);
    snprintf(line, sizeof(line), "N0_CALL %.62s00\n", rfc8032[1].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), -1);
    CHECK_EQ(db.n, 3);

    fart_hex_decode(rfc8032[0].pub, pub, 32);
    fart_key_id(pub, id);
    k = fart_keydb_find_id(&db, id);
    CHECK(k != NULL);
    if (k) {
        CHECK(strcmp(k->callsign, "N0CALL") == 0);
        CHECK_EQ(k->flags, FART_KEY_FLAG_HOTSPOT);
        CHECK(memcmp(k->pub, pub, 32) == 0);
    }
    id[0] ^= 1;
    CHECK(fart_keydb_find_id(&db, id) == NULL);
    CHECK(fart_keydb_has_callsign(&db, "n0call"));
    CHECK(fart_keydb_has_callsign(&db, "ab1cde/p"));
    CHECK(!fart_keydb_has_callsign(&db, "AB1CDE"));
    CHECK(!fart_keydb_has_callsign(&db, "not a callsign"));
    fart_keydb_free(&db);

    /* the example file of the repository */
    fart_keydb_init(&db);
    CHECK_EQ(fart_keydb_load(&db, SOURCE_DIR "/configs/known_keys.example",
                             err, sizeof(err)), 0);
    CHECK_EQ(db.n, 2);
    CHECK(fart_keydb_has_callsign(&db, "N0CALL-7"));
    fart_keydb_free(&db);

    /* a callsign has one verified key: a second one is refused, a heard
     * or a denied key of the callsign is not */
    fart_keydb_init(&db);
    snprintf(line, sizeof(line), "N0CALL %s\n", rfc8032[0].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), 0);
    snprintf(line, sizeof(line), "n0call %s hotspot\n", rfc8032[1].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), -1);
    CHECK(strstr(err, "verified key already") != NULL);
    fart_hex_decode(rfc8032[1].pub, pub, 32);
    CHECK_EQ(fart_keydb_add(&db, "N0CALL", pub, 0), -2);
    CHECK_EQ(fart_keydb_add(&db, "N0CALL", pub, FART_KEY_FLAG_HEARD), 0);
    snprintf(line, sizeof(line), "N0CALL %s deny\n", rfc8032[2].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), 0);
    CHECK_EQ(db.n, 3);
    CHECK_EQ(fart_keydb_add(&db, "N1CALL", pub, 0), -1); /* the key is there */
    fart_keydb_free(&db);

    /* a callsign that has only a denied key counts as not known */
    fart_keydb_init(&db);
    snprintf(line, sizeof(line), "N0CALL %s deny\n", rfc8032[2].pub);
    CHECK_EQ(fart_keydb_parse_line(&db, line, err, sizeof(err)), 0);
    CHECK(!fart_keydb_has_callsign(&db, "N0CALL"));
    CHECK_EQ(fart_keydb_load(&db, "/nonexistent/known_keys", err,
                             sizeof(err)), -1);
    fart_keydb_free(&db);
}

/* The fingerprint for people: BLAKE2b-80 of the public key in Crockford
 * base32. The values are from Python: hashlib.blake2b(pub,
 * digest_size=10). */
static void test_fingerprint(void)
{
    uint8_t pub[FART_PUBKEY_LEN];
    char fp[FART_FP_TEXT_LEN], t[FART_FP_TEXT_LEN];
    struct fart_keydb db;

    CHECK(fart_hex_decode(rfc8032[0].pub, pub, sizeof(pub)) == 0);
    fart_key_fingerprint(pub, fp);
    CHECK(strcmp(fp, "VBGN-427J-6XZK-4V7T") == 0);
    fart_keydb_init(&db);
    CHECK(fart_keydb_add(&db, "N0CALL", pub, 0) == 0);
    CHECK(fart_hex_decode(rfc8032[1].pub, pub, sizeof(pub)) == 0);
    fart_key_fingerprint(pub, fp);
    CHECK(strcmp(fp, "VS26-JA5Z-FG63-MWDM") == 0);
    CHECK(fart_keydb_find_fp(&db, fp) == NULL);
    /* as somebody types it: lower case, no dashes, O for 0, I and L for 1 */
    char typed[40];
    size_t o = 0;
    for (const char *c = "VBGN-427J-6XZK-4V7T"; *c; c++) {
        if (*c == '-')
            continue;
        typed[o] = *c == '0' ? 'o' : *c == '1' ? (o & 1 ? 'i' : 'L')
                   : (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
        o++;
    }
    typed[o] = '\0';
    CHECK(fart_fingerprint_norm(typed, t) == 0);
    CHECK(strcmp(t, "VBGN-427J-6XZK-4V7T") == 0);
    CHECK(fart_keydb_find_fp(&db, t) == &db.key[0]);
    CHECK(fart_fingerprint_norm("7K3M-Q9TX-B2HD", t) == -1);      /* short */
    CHECK(fart_fingerprint_norm("7K3M-Q9TX-B2HD-0VNU", t) == -1); /* U */
    CHECK(fart_fingerprint_norm("N0CALL", t) == -1);
    fart_keydb_free(&db);
}

/* The known-keys file at run time: the mark "heard", the time, and one
 * key changed with all other lines kept. */
static void test_keyfile_update(void)
{
    char path[256], err[256], line[256];
    uint8_t pa[FART_PUBKEY_LEN], pb[FART_PUBKEY_LEN];
    struct fart_keydb db;
    const struct fart_known_key *k;
    FILE *f;
    int comments = 0;

    snprintf(path, sizeof(path), "/tmp/fart-test-keys-%d", (int)getpid());
    unlink(path);
    CHECK(fart_hex_decode(rfc8032[0].pub, pa, sizeof(pa)) == 0);
    CHECK(fart_hex_decode(rfc8032[1].pub, pb, sizeof(pb)) == 0);
    /* a missing file is made */
    CHECK(fart_keyfile_update(path, "n0call", pa, FART_KEY_FLAG_HEARD,
                              1700000000, false, err, sizeof(err)) == 0);
    f = fopen(path, "a");
    CHECK(f != NULL);
    fprintf(f, "# a comment of the operator\n");
    fclose(f);
    CHECK(fart_keyfile_update(path, "N0CALL-7", pb, FART_KEY_FLAG_HOTSPOT, 0,
                              false, err, sizeof(err)) == 0);
    fart_keydb_init(&db);
    CHECK(fart_keydb_load(&db, path, err, sizeof(err)) == 0);
    CHECK(db.n == 2);
    k = fart_keydb_find_pub(&db, pa);
    CHECK(k && k->flags == FART_KEY_FLAG_HEARD && k->since == 1700000000);
    CHECK(k && strcmp(k->callsign, "N0CALL") == 0);
    /* a heard key is no key of its callsign: nobody confirmed it */
    CHECK(!fart_keydb_has_callsign(&db, "N0CALL"));
    CHECK(fart_keydb_has_callsign(&db, "N0CALL-7"));
    CHECK(fart_keydb_find_callsign(&db, "n0call", NULL, 0) == 1);
    fart_keydb_free(&db);

    /* the operator confirms the heard key, then denies the other one */
    CHECK(fart_keyfile_update(path, "N0CALL", pa, 0, 1700000100, false, err,
                              sizeof(err)) == 0);
    CHECK(fart_keyfile_update(path, "N0CALL-7", pb, FART_KEY_FLAG_DENY, 0,
                              false, err, sizeof(err)) == 0);
    fart_keydb_init(&db);
    CHECK(fart_keydb_load(&db, path, err, sizeof(err)) == 0);
    CHECK(db.n == 2);
    k = fart_keydb_find_pub(&db, pa);
    CHECK(k && k->flags == 0 && k->since == 1700000100);
    k = fart_keydb_find_pub(&db, pb);
    CHECK(k && k->flags == FART_KEY_FLAG_DENY);
    fart_keydb_free(&db);
    /* Several changes in one step, as for a station with a new key:
     * the old key gets the deny mark and the new one is verified. A
     * change that can not be written leaves the file as it was. */
    {
        struct fart_keyfile_change ch[2] = {
            { .callsign = "N0CALL", .pub = pa, .flags = FART_KEY_FLAG_DENY,
              .since = 1700000200 },
            { .callsign = "N0CALL", .pub = pb, .flags = FART_KEY_FLAG_HOTSPOT,
              .since = 1700000200 },
        };
        struct fart_keyfile_change bad[2] = { ch[0], ch[1] };

        bad[0].flags = 0;
        bad[1].callsign = "N0 CALL";
        CHECK(fart_keyfile_change(path, bad, 2, true, err, sizeof(err)) == -1);
        fart_keydb_init(&db);
        CHECK(fart_keydb_load(&db, path, err, sizeof(err)) == 0);
        k = fart_keydb_find_pub(&db, pb);
        CHECK(db.n == 2 && k && k->flags == FART_KEY_FLAG_DENY &&
              !strcmp(k->callsign, "N0CALL-7"));
        fart_keydb_free(&db);
        CHECK(fart_keyfile_change(path, ch, 2, true, err, sizeof(err)) == 0);
        fart_keydb_init(&db);
        CHECK(fart_keydb_load(&db, path, err, sizeof(err)) == 0);
        CHECK(db.n == 2);
        k = fart_keydb_find_pub(&db, pa);
        CHECK(k && k->flags == FART_KEY_FLAG_DENY && k->since == 1700000200);
        k = fart_keydb_find_pub(&db, pb);
        CHECK(k && k->flags == FART_KEY_FLAG_HOTSPOT &&
              !strcmp(k->callsign, "N0CALL"));
        fart_keydb_free(&db);
        /* back to the state of before for the checks below */
        CHECK(fart_keyfile_update(path, "N0CALL", pa, 0, 1700000100, false,
                                  err, sizeof(err)) == 0);
        CHECK(fart_keyfile_update(path, "N0CALL-7", pb, FART_KEY_FLAG_DENY, 0,
                                  false, err, sizeof(err)) == 0);
    }
    /* remove one: the other and the comment stay */
    CHECK(fart_keyfile_update(path, "", pa, 0, 0, true, err, sizeof(err)) == 0);
    fart_keydb_init(&db);
    CHECK(fart_keydb_load(&db, path, err, sizeof(err)) == 0);
    CHECK(db.n == 1 && fart_keydb_find_pub(&db, pb));
    fart_keydb_free(&db);
    f = fopen(path, "r");
    while (f && fgets(line, sizeof(line), f))
        comments += line[0] == '#';
    if (f)
        fclose(f);
    CHECK(comments == 1);
    /* a bad time is an error with the line number */
    f = fopen(path, "a");
    fprintf(f, "N0CALL %s since=yesterday\n", rfc8032[0].pub);
    fclose(f);
    fart_keydb_init(&db);
    CHECK(fart_keydb_load(&db, path, err, sizeof(err)) == -1);
    CHECK(strstr(err, ":3:") != NULL);
    fart_keydb_free(&db);
    unlink(path);
}

static void test_hex(void)
{
    uint8_t b[4];
    char s[9];

    CHECK_EQ(fart_hex_decode("00ffA5b6", b, 4), 0);
    CHECK_EQ(b[0], 0x00);
    CHECK_EQ(b[1], 0xff);
    CHECK_EQ(b[2], 0xa5);
    CHECK_EQ(b[3], 0xb6);
    fart_hex_encode(b, 4, s);
    CHECK(strcmp(s, "00ffa5b6") == 0);
    CHECK_EQ(fart_hex_decode("00ffA5b", b, 4), -1);
    CHECK_EQ(fart_hex_decode("00ffA5b6a", b, 4), -1);
    CHECK_EQ(fart_hex_decode("00ffA5bg", b, 4), -1);
}

int main(void)
{
    RUN(test_rfc8032_vectors);
    RUN(test_tamper);
    RUN(test_random);
    RUN(test_key_files);
    RUN(test_keydb);
    RUN(test_fingerprint);
    RUN(test_keyfile_update);
    RUN(test_hex);
    TEST_END();
}
