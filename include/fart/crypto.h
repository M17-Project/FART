/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Signatures for the FART control frames: Ed25519 (RFC 8032) from the
 * Monocypher library, key files and the known-keys database.
 *
 * FART signs, it never encrypts. A signature proves who sent a control
 * frame; every frame stays readable for everybody.
 *
 * The MAC does not call this code. The daemon gives the MAC the sign and
 * verify hooks of struct fart_mac_ops; the hooks call the functions here.
 *
 * Files
 * -----
 * Secret key file:  the 32-byte Ed25519 seed (RFC 8032 "private key"),
 *                   raw binary, exactly 32 bytes, file mode 0600. The
 *                   loader refuses a file that the group or others can
 *                   read.
 * Public key file:  one text line "CALLSIGN PUBKEY", PUBKEY = 64 hex
 *                   digits. fart-keygen writes it as <secret file>.pub.
 *                   The line is in the format of the known-keys file.
 * Known-keys file:  text, one key per line:
 *                       CALLSIGN PUBKEY [FLAG...]
 *                   '#' starts a comment. Flags:
 *                       hotspot   this key may sign BEACON, ACCEPT and
 *                                 REJECT frames (a hotspot)
 *                       deny      the key is known but not welcome
 *                       heard     the key was heard on the air with this
 *                                 callsign and nobody has confirmed it:
 *                                 it is not verified
 *                       since=T   when the key came into the file, UTC
 *                                 as 2026-11-23T01:02:03Z
 *                   A callsign can have more than one key (one per
 *                   device). A key has one callsign.
 */
#ifndef FART_CRYPTO_H
#define FART_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FART_SEED_LEN    32u
#define FART_PUBKEY_LEN  32u
#define FART_SIG_LEN     64u
/* Key id: the first 8 bytes of the public key. It is in each AUTH TLV
 * and selects the key in the known-keys database. */
#define FART_KEYID_LEN   8u
#define FART_KEY_CALLSIGN_MAX 16u

#define FART_KEY_FLAG_HOTSPOT 0x0001u
#define FART_KEY_FLAG_DENY    0x0002u
#define FART_KEY_FLAG_HEARD   0x0004u

struct fart_keypair {
    uint8_t seed[FART_SEED_LEN];
    uint8_t pub[FART_PUBKEY_LEN];
    uint8_t secret[64];          /* expanded form for the signer */
};

/* Fill `buf` with random bytes of the operating system. Returns 0 or -1. */
int  fart_random(uint8_t *buf, size_t len);

/* Derive the key pair from a seed. */
void fart_key_from_seed(struct fart_keypair *kp,
                        const uint8_t seed[FART_SEED_LEN]);
/* New key pair from fart_random(). Returns 0 or -1. */
int  fart_key_generate(struct fart_keypair *kp);
/* Overwrite the secret parts with zeros. */
void fart_key_wipe(struct fart_keypair *kp);

/* Write the secret key file `path` (mode 0600, it must not exist) and
 * the public key file `path`.pub. `callsign` is the name on the public
 * line. Returns 0, or -1 with a text in err. */
int  fart_key_save(const struct fart_keypair *kp, const char *path,
                   const char *callsign, char *err, size_t errlen);
/* Read a secret key file. Returns 0, or -1 with a text in err. */
int  fart_key_load(struct fart_keypair *kp, const char *path, char *err,
                   size_t errlen);

void fart_key_id(const uint8_t pub[FART_PUBKEY_LEN],
                 uint8_t id[FART_KEYID_LEN]);

/* Ed25519 signature of msg. */
void fart_sign(const struct fart_keypair *kp, const uint8_t *msg, size_t len,
               uint8_t sig[FART_SIG_LEN]);
/* Returns 0 if the signature is good, -1 if not. */
int  fart_verify(const uint8_t pub[FART_PUBKEY_LEN], const uint8_t *msg,
                 size_t len, const uint8_t sig[FART_SIG_LEN]);

/* Hex helpers. fart_hex_decode() returns 0 if `hex` is exactly 2 * len
 * hex digits. `out` of fart_hex_encode() has 2 * len + 1 bytes. */
int  fart_hex_decode(const char *hex, uint8_t *out, size_t len);
void fart_hex_encode(const uint8_t *in, size_t len, char *out);

/* Known-keys database. */
struct fart_known_key {
    char     callsign[FART_KEY_CALLSIGN_MAX + 1]; /* upper case */
    uint8_t  pub[FART_PUBKEY_LEN];
    uint32_t flags;                               /* FART_KEY_FLAG_* */
    int64_t  since;                               /* Unix time, 0 = none */
};

struct fart_keydb {
    struct fart_known_key *key;
    size_t n, cap;
};

void fart_keydb_init(struct fart_keydb *db);
void fart_keydb_free(struct fart_keydb *db);
/* Add one key. Returns 0, -1 for a bad callsign, a duplicate key or no
 * memory, and -2 for a second verified key (without the flags deny and
 * heard) of a callsign: a callsign has one verified key. */
int  fart_keydb_add(struct fart_keydb *db, const char *callsign,
                    const uint8_t pub[FART_PUBKEY_LEN], uint32_t flags);
/* Parse one line of a known-keys file into the database. Returns 0 (also
 * for an empty line or a comment), or -1 with a text in err. */
int  fart_keydb_parse_line(struct fart_keydb *db, const char *line,
                           char *err, size_t errlen);
/* Load a known-keys file on top of the database. On error writes
 * "file:line: ..." to err and returns -1. */
int  fart_keydb_load(struct fart_keydb *db, const char *path, char *err,
                     size_t errlen);
/* The key with this key id, or NULL. */
const struct fart_known_key *fart_keydb_find_id(const struct fart_keydb *db,
                                                const uint8_t id[FART_KEYID_LEN]);
/* True if the database has a verified key (without the flags deny and
 * heard) for the callsign. The comparison ignores the letter case. */
bool fart_keydb_has_callsign(const struct fart_keydb *db,
                             const char *callsign);

/* The key with exactly this public key, or NULL. */
const struct fart_known_key *fart_keydb_find_pub(const struct fart_keydb *db,
                                                 const uint8_t pub[FART_PUBKEY_LEN]);
/* The keys of a callsign: fills out[] up to cap, returns their number. */
size_t fart_keydb_find_callsign(const struct fart_keydb *db,
                                const char *callsign,
                                const struct fart_known_key **out, size_t cap);

/*
 * Change one key in a known-keys file: the line of `pub` is removed, and
 * unless `remove` is set the line "CALLSIGN PUBKEY [FLAG...]" is added at
 * the end (with since=T if `since` is not 0). All other lines, comments included, stay as they are. A
 * missing file is made (mode 0644). The new file replaces the old one
 * in one step (rename). Returns 0, or -1 with a text in err.
 */
int  fart_keyfile_update(const char *path, const char *callsign,
                         const uint8_t pub[FART_PUBKEY_LEN], uint32_t flags,
                         int64_t since, bool remove, char *err,
                         size_t errlen);

/*
 * Change several keys of a known-keys file in one step: the lines of
 * all keys of `ch` are removed, and one line is added for every change
 * that is not a removal. The file with all changes replaces the old one
 * with one rename, so a reader or a power failure finds either the old
 * file or the new one, never a state in between. With `sync` the new
 * file and its directory are written to the storage before the call
 * returns (fsync), which can take some milliseconds. Returns 0, or -1
 * with a text in err, and then the file is unchanged.
 */
struct fart_keyfile_change {
    const char *callsign;       /* not used for a removal                */
    const uint8_t *pub;         /* FART_PUBKEY_LEN bytes                 */
    uint32_t flags;             /* FART_KEY_FLAG_*                       */
    int64_t since;              /* Unix time, 0 = no since= field        */
    bool remove;
};
int  fart_keyfile_change(const char *path,
                         const struct fart_keyfile_change *ch, size_t n,
                         bool sync, char *err, size_t errlen);

/*
 * Fingerprint of a public key: the 10-byte BLAKE2b digest of the 32 key
 * bytes, written as 16 characters of Crockford base32 (0-9 and A-Z
 * without I, L, O, U) in four groups, for example "7K3M-Q9TX-B2HD-0VNC".
 * FART never sends it on air. The two operators compare it over another
 * channel, in person, by phone or any other way.
 */
#define FART_FP_LEN      10u
#define FART_FP_TEXT_LEN 20u  /* 16 characters, 3 dashes, NUL */
void fart_key_fingerprint(const uint8_t pub[FART_PUBKEY_LEN],
                          char out[FART_FP_TEXT_LEN]);
/* Normalise a typed fingerprint to the form above: drop dashes and
 * spaces, convert lower case to upper case, and read the letters that
 * Crockford base32 does not have as the digits they look like (O = 0,
 * I and L = 1). Returns 0, or -1 if the result is not 16 valid
 * characters. */
int  fart_fingerprint_norm(const char *in, char out[FART_FP_TEXT_LEN]);
/* The key with this fingerprint (in the form of fart_fingerprint_norm()),
 * or NULL. */
const struct fart_known_key *fart_keydb_find_fp(const struct fart_keydb *db,
                                                const char *fp);

#endif /* FART_CRYPTO_H */
