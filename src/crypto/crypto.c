/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Ed25519 signatures, key files and the known-keys database. See
 * fart/crypto.h for the file formats. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fart/crypto.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"

static void errf(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

int fart_random(uint8_t *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = getrandom(buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

void fart_key_from_seed(struct fart_keypair *kp,
                        const uint8_t seed[FART_SEED_LEN])
{
    uint8_t tmp[FART_SEED_LEN];

    /* crypto_ed25519_key_pair() wipes the seed buffer it gets. */
    memcpy(tmp, seed, sizeof(tmp));
    memmove(kp->seed, seed, FART_SEED_LEN);
    crypto_ed25519_key_pair(kp->secret, kp->pub, tmp);
}

int fart_key_generate(struct fart_keypair *kp)
{
    uint8_t seed[FART_SEED_LEN];

    if (fart_random(seed, sizeof(seed)) != 0)
        return -1;
    fart_key_from_seed(kp, seed);
    crypto_wipe(seed, sizeof(seed));
    return 0;
}

void fart_key_wipe(struct fart_keypair *kp)
{
    crypto_wipe(kp->seed, sizeof(kp->seed));
    crypto_wipe(kp->secret, sizeof(kp->secret));
}

void fart_key_id(const uint8_t pub[FART_PUBKEY_LEN],
                 uint8_t id[FART_KEYID_LEN])
{
    memcpy(id, pub, FART_KEYID_LEN);
}

void fart_sign(const struct fart_keypair *kp, const uint8_t *msg, size_t len,
               uint8_t sig[FART_SIG_LEN])
{
    crypto_ed25519_sign(sig, kp->secret, msg, len);
}

int fart_verify(const uint8_t pub[FART_PUBKEY_LEN], const uint8_t *msg,
                size_t len, const uint8_t sig[FART_SIG_LEN])
{
    return crypto_ed25519_check(sig, pub, msg, len) == 0 ? 0 : -1;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int fart_hex_decode(const char *hex, uint8_t *out, size_t len)
{
    if (strlen(hex) != 2 * len)
        return -1;
    for (size_t i = 0; i < len; i++) {
        int a = hexval((unsigned char)hex[2 * i]);
        int b = hexval((unsigned char)hex[2 * i + 1]);
        if (a < 0 || b < 0)
            return -1;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return 0;
}

void fart_hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char d[] = "0123456789abcdef";

    for (size_t i = 0; i < len; i++) {
        out[2 * i] = d[in[i] >> 4];
        out[2 * i + 1] = d[in[i] & 15];
    }
    out[2 * len] = '\0';
}

/* Callsign of a key: 1..16 characters of A-Z, 0-9, '-', '/', '.', stored
 * in upper case (the alphabet of the MAC). */
static int callsign_norm(const char *in, char out[FART_KEY_CALLSIGN_MAX + 1])
{
    size_t n = strlen(in);

    if (n == 0 || n > FART_KEY_CALLSIGN_MAX)
        return -1;
    for (size_t i = 0; i < n; i++) {
        int c = toupper((unsigned char)in[i]);
        if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') && c != '-' &&
            c != '/' && c != '.')
            return -1;
        out[i] = (char)c;
    }
    out[n] = '\0';
    return 0;
}

int fart_key_save(const struct fart_keypair *kp, const char *path,
                  const char *callsign, char *err, size_t errlen)
{
    char cs[FART_KEY_CALLSIGN_MAX + 1], hex[2 * FART_PUBKEY_LEN + 1];
    char pubpath[4096];
    FILE *f;
    int fd;

    if (callsign_norm(callsign, cs) != 0) {
        errf(err, errlen, "callsign: 1..16 characters of A-Z, 0-9, '-', "
                          "'/', '.'");
        return -1;
    }
    if (snprintf(pubpath, sizeof(pubpath), "%s.pub", path) >=
        (int)sizeof(pubpath)) {
        errf(err, errlen, "%s: path too long", path);
        return -1;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    if (write(fd, kp->seed, FART_SEED_LEN) != (ssize_t)FART_SEED_LEN ||
        close(fd) != 0) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        unlink(path);
        return -1;
    }
    f = fopen(pubpath, "w");
    if (!f) {
        errf(err, errlen, "%s: %s", pubpath, strerror(errno));
        return -1;
    }
    fart_hex_encode(kp->pub, FART_PUBKEY_LEN, hex);
    fprintf(f, "%s %s\n", cs, hex);
    if (fclose(f) != 0) {
        errf(err, errlen, "%s: %s", pubpath, strerror(errno));
        return -1;
    }
    return 0;
}

int fart_key_load(struct fart_keypair *kp, const char *path, char *err,
                  size_t errlen)
{
    uint8_t seed[FART_SEED_LEN + 1];
    struct stat sb;
    ssize_t n;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0 || fstat(fd, &sb) != 0) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    if (sb.st_mode & (S_IRWXG | S_IRWXO)) {
        errf(err, errlen, "%s: the secret key file is open to the group or "
                          "to others (mode %o); use chmod 600", path,
             (unsigned)(sb.st_mode & 0777));
        close(fd);
        return -1;
    }
    n = read(fd, seed, sizeof(seed));
    close(fd);
    if (n != (ssize_t)FART_SEED_LEN) {
        errf(err, errlen, "%s: a secret key file has exactly %u bytes", path,
             FART_SEED_LEN);
        crypto_wipe(seed, sizeof(seed));
        return -1;
    }
    fart_key_from_seed(kp, seed);
    crypto_wipe(seed, sizeof(seed));
    return 0;
}

/* ---------------------------------------------------------- known keys */

void fart_keydb_init(struct fart_keydb *db)
{
    memset(db, 0, sizeof(*db));
}

void fart_keydb_free(struct fart_keydb *db)
{
    free(db->key);
    memset(db, 0, sizeof(*db));
}

int fart_keydb_add(struct fart_keydb *db, const char *callsign,
                   const uint8_t pub[FART_PUBKEY_LEN], uint32_t flags)
{
    struct fart_known_key k;

    memset(&k, 0, sizeof(k));
    if (callsign_norm(callsign, k.callsign) != 0)
        return -1;
    /* The key id selects the key: two keys with one id can not be told
     * apart, so the second one is refused. */
    if (fart_keydb_find_id(db, pub))
        return -1;
    /* A callsign has one verified key. With two of them a station with
     * the second key would pass as the station of the first one. */
    if (!(flags & (FART_KEY_FLAG_DENY | FART_KEY_FLAG_HEARD)) &&
        fart_keydb_has_callsign(db, k.callsign))
        return -2;
    if (db->n == db->cap) {
        size_t cap = db->cap ? 2 * db->cap : 16;
        struct fart_known_key *p = realloc(db->key, cap * sizeof(*p));
        if (!p)
            return -1;
        db->key = p;
        db->cap = cap;
    }
    memcpy(k.pub, pub, FART_PUBKEY_LEN);
    k.flags = flags;
    db->key[db->n++] = k;
    return 0;
}

int fart_keydb_parse_line(struct fart_keydb *db, const char *line, char *err,
                          size_t errlen)
{
    char buf[512], *save = NULL, *cs, *hex, *w;
    uint8_t pub[FART_PUBKEY_LEN];
    uint32_t flags = 0;
    int64_t since = 0;

    if (strlen(line) >= sizeof(buf)) {
        errf(err, errlen, "line too long");
        return -1;
    }
    strcpy(buf, line);
    w = strchr(buf, '#');
    if (w)
        *w = '\0';
    cs = strtok_r(buf, " \t\r\n", &save);
    if (!cs)
        return 0;
    hex = strtok_r(NULL, " \t\r\n", &save);
    if (!hex || fart_hex_decode(hex, pub, FART_PUBKEY_LEN) != 0) {
        errf(err, errlen, "expected 'CALLSIGN PUBKEY [FLAG...]', PUBKEY = "
                          "64 hex digits");
        return -1;
    }
    while ((w = strtok_r(NULL, " \t\r\n", &save)) != NULL) {
        if (!strcmp(w, "hotspot")) {
            flags |= FART_KEY_FLAG_HOTSPOT;
        } else if (!strcmp(w, "deny")) {
            flags |= FART_KEY_FLAG_DENY;
        } else if (!strcmp(w, "heard")) {
            flags |= FART_KEY_FLAG_HEARD;
        } else if (!strncmp(w, "since=", 6)) {
            struct tm tm;
            const char *e;

            memset(&tm, 0, sizeof(tm));
            e = strptime(w + 6, "%Y-%m-%dT%H:%M:%SZ", &tm);
            if (!e || *e) {
                errf(err, errlen, "since=%s is not a time like "
                                  "2026-11-23T01:02:03Z", w + 6);
                return -1;
            }
            since = (int64_t)timegm(&tm);
        } else {
            errf(err, errlen, "unknown flag '%s' (hotspot, deny, heard, "
                              "since=TIME)", w);
            return -1;
        }
    }
    int rc = fart_keydb_add(db, cs, pub, flags);

    if (rc == -2) {
        errf(err, errlen, "'%s' has a verified key already, and a callsign "
                          "has one key: remove the old line", cs);
        return -1;
    }
    if (rc != 0) {
        errf(err, errlen, "bad callsign '%s', or the key is in the file "
                          "twice", cs);
        return -1;
    }
    db->key[db->n - 1].since = since;
    return 0;
}

int fart_keydb_load(struct fart_keydb *db, const char *path, char *err,
                    size_t errlen)
{
    char line[512], msg[160];
    FILE *f = fopen(path, "r");
    int ln = 0;

    if (!f) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        ln++;
        if (fart_keydb_parse_line(db, line, msg, sizeof(msg)) != 0) {
            errf(err, errlen, "%s:%d: %s", path, ln, msg);
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    return 0;
}

const struct fart_known_key *fart_keydb_find_id(const struct fart_keydb *db,
                                                const uint8_t id[FART_KEYID_LEN])
{
    for (size_t i = 0; i < db->n; i++)
        if (memcmp(db->key[i].pub, id, FART_KEYID_LEN) == 0)
            return &db->key[i];
    return NULL;
}

bool fart_keydb_has_callsign(const struct fart_keydb *db, const char *callsign)
{
    char cs[FART_KEY_CALLSIGN_MAX + 1];

    if (callsign_norm(callsign, cs) != 0)
        return false;
    for (size_t i = 0; i < db->n; i++)
        if (!(db->key[i].flags & (FART_KEY_FLAG_DENY | FART_KEY_FLAG_HEARD)) &&
            strcmp(db->key[i].callsign, cs) == 0)
            return true;
    return false;
}

const struct fart_known_key *fart_keydb_find_pub(const struct fart_keydb *db,
                                                 const uint8_t pub[FART_PUBKEY_LEN])
{
    for (size_t i = 0; i < db->n; i++)
        if (memcmp(db->key[i].pub, pub, FART_PUBKEY_LEN) == 0)
            return &db->key[i];
    return NULL;
}

size_t fart_keydb_find_callsign(const struct fart_keydb *db,
                                const char *callsign,
                                const struct fart_known_key **out, size_t cap)
{
    char cs[FART_KEY_CALLSIGN_MAX + 1];
    size_t n = 0;

    if (callsign_norm(callsign, cs) != 0)
        return 0;
    for (size_t i = 0; i < db->n; i++) {
        if (strcmp(db->key[i].callsign, cs) != 0)
            continue;
        if (out && n < cap)
            out[n] = &db->key[i];
        n++;
    }
    return n;
}

static const char crockford[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

void fart_key_fingerprint(const uint8_t pub[FART_PUBKEY_LEN],
                          char out[FART_FP_TEXT_LEN])
{
    uint8_t h[FART_FP_LEN];
    size_t o = 0;

    crypto_blake2b(h, sizeof(h), pub, FART_PUBKEY_LEN);
    /* 80 bits are 16 symbols of 5 bits, the first bit first */
    for (unsigned k = 0; k < 16; k++) {
        unsigned bit = 5 * k, v = 0;

        for (unsigned b = 0; b < 5; b++, bit++)
            v = v << 1 | ((h[bit / 8] >> (7 - bit % 8)) & 1u);
        if (k && k % 4 == 0)
            out[o++] = '-';
        out[o++] = crockford[v];
    }
    out[o] = '\0';
}

int fart_fingerprint_norm(const char *in, char out[FART_FP_TEXT_LEN])
{
    size_t n = 0, o = 0;

    for (; *in; in++) {
        int c = toupper((unsigned char)*in);

        if (c == '-' || c == ' ')
            continue;
        if (c == 'O')
            c = '0';
        else if (c == 'I' || c == 'L')
            c = '1';
        if (!strchr(crockford, c) || n == 16)
            return -1;
        if (n && n % 4 == 0)
            out[o++] = '-';
        out[o++] = (char)c;
        n++;
    }
    out[o] = '\0';
    return n == 16 ? 0 : -1;
}

const struct fart_known_key *fart_keydb_find_fp(const struct fart_keydb *db,
                                                const char *fp)
{
    char t[FART_FP_TEXT_LEN];

    for (size_t i = 0; i < db->n; i++) {
        fart_key_fingerprint(db->key[i].pub, t);
        if (strcmp(t, fp) == 0)
            return &db->key[i];
    }
    return NULL;
}

/* True if `line` is a key line with the public key `hex`. */
static bool line_has_key(const char *line, const char *hex)
{
    char buf[512], *save = NULL, *w;

    if (strlen(line) >= sizeof(buf))
        return false;
    strcpy(buf, line);
    w = strchr(buf, '#');
    if (w)
        *w = '\0';
    if (!strtok_r(buf, " \t\r\n", &save))
        return false;
    w = strtok_r(NULL, " \t\r\n", &save);
    return w && strcasecmp(w, hex) == 0;
}

/* Write the directory entry of `path` to the storage. */
static int dir_sync(const char *path)
{
    char dir[4096];
    const char *slash = strrchr(path, '/');
    int fd, rc;

    if (!slash)
        snprintf(dir, sizeof(dir), ".");
    else if (slash == path)
        snprintf(dir, sizeof(dir), "/");
    else
        snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    rc = fsync(fd);
    close(fd);
    return rc;
}

int fart_keyfile_change(const char *path,
                        const struct fart_keyfile_change *ch, size_t n,
                        bool sync, char *err, size_t errlen)
{
    char cs[FART_KEY_CALLSIGN_MAX + 1], hex[2 * FART_PUBKEY_LEN + 1];
    char tmp[4096], line[512];
    FILE *in, *out;
    bool nl = true;

    for (size_t i = 0; i < n; i++)
        if (!ch[i].remove && callsign_norm(ch[i].callsign, cs) != 0) {
            errf(err, errlen, "callsign: 1..16 characters of A-Z, 0-9, '-', "
                              "'/', '.'");
            return -1;
        }
    if (snprintf(tmp, sizeof(tmp), "%s.new.%ld", path, (long)getpid()) >=
        (int)sizeof(tmp)) {
        errf(err, errlen, "%s: path too long", path);
        return -1;
    }
    out = fopen(tmp, "w");
    if (!out) {
        errf(err, errlen, "%s: %s", tmp, strerror(errno));
        return -1;
    }
    in = fopen(path, "r");
    if (!in && errno != ENOENT) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        fclose(out);
        unlink(tmp);
        return -1;
    }
    while (in && fgets(line, sizeof(line), in)) {
        size_t len = strlen(line);
        bool drop = false;

        for (size_t i = 0; i < n && !drop; i++) {
            fart_hex_encode(ch[i].pub, FART_PUBKEY_LEN, hex);
            drop = line_has_key(line, hex);
        }
        if (drop)
            continue;
        fputs(line, out);
        nl = len && line[len - 1] == '\n';
    }
    if (in)
        fclose(in);
    for (size_t i = 0; i < n; i++) {
        char ts[40] = "";

        if (ch[i].remove)
            continue;
        if (!nl)
            fputc('\n', out);
        nl = true;
        if (ch[i].since) {
            time_t t = (time_t)ch[i].since;
            struct tm tm;

            gmtime_r(&t, &tm);
            strftime(ts, sizeof(ts), " since=%Y-%m-%dT%H:%M:%SZ", &tm);
        }
        callsign_norm(ch[i].callsign, cs);
        fart_hex_encode(ch[i].pub, FART_PUBKEY_LEN, hex);
        fprintf(out, "%s %s%s%s%s%s\n", cs, hex,
                (ch[i].flags & FART_KEY_FLAG_HOTSPOT) ? " hotspot" : "",
                (ch[i].flags & FART_KEY_FLAG_DENY) ? " deny" : "",
                (ch[i].flags & FART_KEY_FLAG_HEARD) ? " heard" : "", ts);
    }
    /* a write that failed earlier (full file system) leaves the error
     * flag of the stream, and a later flush can succeed */
    if (ferror(out)) {
        errf(err, errlen, "%s: write error", tmp);
        fclose(out);
        unlink(tmp);
        return -1;
    }
    if (fflush(out) != 0 || (sync && fsync(fileno(out)) != 0)) {
        errf(err, errlen, "%s: %s", tmp, strerror(errno));
        fclose(out);
        unlink(tmp);
        return -1;
    }
    if (fclose(out) != 0) {
        errf(err, errlen, "%s: %s", tmp, strerror(errno));
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    /* the rename is done: a failure here does not undo it */
    if (sync)
        (void)dir_sync(path);
    return 0;
}

/* One key, and no fsync: the daemon calls this from its sample loop for
 * every key that it hears. */
int fart_keyfile_update(const char *path, const char *callsign,
                        const uint8_t pub[FART_PUBKEY_LEN], uint32_t flags,
                        int64_t since, bool remove, char *err, size_t errlen)
{
    const struct fart_keyfile_change ch = {
        .callsign = callsign, .pub = pub, .flags = flags, .since = since,
        .remove = remove,
    };

    return fart_keyfile_change(path, &ch, 1, false, err, errlen);
}
