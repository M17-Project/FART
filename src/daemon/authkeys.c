/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Keys of the other stations at run time: keys that were heard on the
 * air go into the known-keys file with the mark "heard", the operator
 * confirms, denies or removes a key (fartctl trust, deny, forget), and
 * the replay state of the MAC is kept in a file across restarts.
 *
 * The known-keys file is the only store. Each change rewrites the file
 * and then reads it again, so what runs is what the file says.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "fart/crypto.h"
#include "log.h"
#include "station.h"

/* More keys than this with the mark "heard" are not kept: the one that
 * was heard first leaves. Confirmed and denied keys are never removed. */
#define HEARD_MAX 64u
/* At most one new heard key in this time: a station that shows a new
 * key with every frame must not keep the daemon busy with the file. */
#define HEARD_GAP_MS 5000.0
/* The replay state goes to its file this often. The counter of this
 * station in the file is this far ahead of the real one, so a daemon
 * that dies between two saves still starts above every counter it
 * used. */
#define STATE_SAVE_MS 60000.0

static void errf(char *err, size_t errlen, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void errf(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static bool key_verified(const struct fart_known_key *k)
{
    return !(k->flags & (FART_KEY_FLAG_DENY | FART_KEY_FLAG_HEARD));
}

/* The MAC pins a verified station to its key. A key of the database
 * `old` that the new one does not hold as a verified key of the same
 * callsign, or that lost its hotspot mark, ends its pins now: this is
 * how the operator lets a station with a new key in. */
static void pins_end(struct fd_station *st, const struct fart_keydb *old)
{
    for (size_t i = 0; i < old->n; i++) {
        const struct fart_known_key *k = &old->key[i];
        const struct fart_known_key *n = fart_keydb_find_pub(&st->keydb,
                                                             k->pub);

        if (!key_verified(k))
            continue;
        if (n && key_verified(n) && !strcmp(n->callsign, k->callsign) &&
            (!(k->flags & FART_KEY_FLAG_HOTSPOT) ||
             (n->flags & FART_KEY_FLAG_HOTSPOT)))
            continue;
        fart_mac_auth_drop_key(st->mac, k->pub);
    }
}

/* A callsign has one verified key. Before `pub` becomes the verified
 * key of `callsign`: is another one there? Then trust and a new line
 * fail, and only fd_auth_replace() moves the callsign to the new key. */
static int callsign_free(struct fd_station *st, const char *callsign,
                         const uint8_t *pub, char *err, size_t errlen)
{
    const struct fart_known_key *hit[8];
    size_t n = fart_keydb_find_callsign(&st->keydb, callsign, hit, 8);
    char fp[FART_FP_TEXT_LEN], nfp[FART_FP_TEXT_LEN];

    if (n > 8)
        n = 8;
    for (size_t i = 0; i < n; i++) {
        if (!key_verified(hit[i]) ||
            !memcmp(hit[i]->pub, pub, FART_PUBKEY_LEN))
            continue;
        fart_key_fingerprint(hit[i]->pub, fp);
        fart_key_fingerprint(pub, nfp);
        errf(err, errlen, "%s has the verified key %s already, and a "
             "callsign has one key. If the station changed its key, "
             "compare the new fingerprint and replace the key (fartctl "
             "replace %s %s)", hit[i]->callsign, fp, hit[i]->callsign, nfp);
        return -1;
    }
    return 0;
}

int fd_auth_reload(struct fd_station *st, char *err, size_t errlen)
{
    struct fart_keydb db;

    if (!st->cfg.known_keys[0]) {
        errf(err, errlen, "no known-keys file ([auth] known_keys)");
        return -1;
    }
    fart_keydb_init(&db);
    /* a file that is not there yet is an empty one */
    if (access(st->cfg.known_keys, F_OK) == 0 &&
        fart_keydb_load(&db, st->cfg.known_keys, err, errlen) != 0) {
        fart_keydb_free(&db);
        return -1;
    }
    struct fart_keydb old = st->keydb;

    st->keydb = db;
    if (st->mac) {
        pins_end(st, &old);
        fart_mac_auth_keys_changed(st->mac);
    }
    fart_keydb_free(&old);
    return 0;
}

const char *fd_auth_key_state(const struct fart_known_key *k)
{
    return (k->flags & FART_KEY_FLAG_DENY) ? "denied" :
           (k->flags & FART_KEY_FLAG_HEARD) ? "heard" : "verified";
}

/* A command of the operator changes one key: write the file and its
 * directory to the storage before the answer, as replace does, so that
 * a power cut after the answer finds the change. A file that a power
 * cut leaves empty would open every callsign in verify-if-known. Then
 * read the file again. The heard keys of fd_auth_strangers_apply() are
 * written without the sync: they come from the air and repeat. */
static int key_write(struct fd_station *st, const char *callsign,
                     const uint8_t *pub, uint32_t flags, bool remove,
                     char *err, size_t errlen)
{
    const struct fart_keyfile_change ch = {
        .callsign = callsign, .pub = pub, .flags = flags,
        .since = remove ? 0 : (int64_t)time(NULL), .remove = remove,
    };

    if (fart_keyfile_change(st->cfg.known_keys, &ch, 1, true, err,
                            errlen) != 0)
        return -1;
    return fd_auth_reload(st, err, errlen);
}

void fd_auth_strangers_apply(struct fd_station *st)
{
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    size_t n = fart_mac_get_strangers(st->mac, sx, FART_MAC_STRANGERS_MAX);
    char err[256], fp[FART_FP_TEXT_LEN];

    st->strangers_dirty = false;
    for (size_t i = 0; i < n; i++) {
        const struct fart_mac_stranger *s = &sx[i];

        if (!s->has_pub || !st->cfg.known_keys[0] ||
            fart_keydb_find_pub(&st->keydb, s->pub))
            continue;
        if (fd_mono_ms() < st->heard_next_ms) {
            st->strangers_dirty = true; /* later */
            return;
        }
        st->heard_next_ms = fd_mono_ms() + HEARD_GAP_MS;
        /* room: the oldest heard key leaves */
        const struct fart_known_key *old = NULL;
        size_t heard = 0;

        for (size_t k = 0; k < st->keydb.n; k++) {
            const struct fart_known_key *c = &st->keydb.key[k];

            if (!(c->flags & FART_KEY_FLAG_HEARD))
                continue;
            heard++;
            if (!old || c->since < old->since)
                old = c;
        }
        if (heard >= HEARD_MAX && old) {
            uint8_t pub[FART_PUBKEY_LEN];

            memcpy(pub, old->pub, sizeof(pub));
            if (fart_keyfile_update(st->cfg.known_keys, "", pub, 0, 0, true,
                                    err, sizeof(err)) != 0)
                fd_log(FD_LOG_WARN, "known keys: %s", err);
        }
        fart_key_fingerprint(s->pub, fp);
        if (fart_keyfile_update(st->cfg.known_keys, s->callsign, s->pub,
                                FART_KEY_FLAG_HEARD, (int64_t)time(NULL),
                                false, err, sizeof(err)) != 0) {
            fd_log(FD_LOG_WARN, "known keys: %s", err);
            continue;
        }
        fd_log(FD_LOG_INFO, "heard the key of %s (0x%04x), fingerprint %s: "
               "not verified%s", s->callsign[0] ? s->callsign : "?", s->addr,
               fp, s->key_changed ? ", ANOTHER key is known for this "
                                    "callsign" : "");
        /* The MAC keeps its strangers: only the database changes. */
        struct fart_keydb db;

        fart_keydb_init(&db);
        if (fart_keydb_load(&db, st->cfg.known_keys, err, sizeof(err)) == 0) {
            fart_keydb_free(&st->keydb);
            st->keydb = db;
        } else {
            fart_keydb_free(&db);
            fd_log(FD_LOG_WARN, "known keys: %s", err);
        }
    }
}

/* Find the key that `who` names: a fingerprint, a key id (16 hex
 * digits) or a callsign with exactly one key that has one of the flags
 * `only_flags` (0 = any key) and none of `not_flags`. */
static const struct fart_known_key *key_resolve(struct fd_station *st,
                                                const char *who,
                                                uint32_t only_flags,
                                                uint32_t not_flags,
                                                char *err, size_t errlen)
{
    const struct fart_known_key *k, *hit[8];
    char fp[FART_FP_TEXT_LEN];
    uint8_t id[FART_KEYID_LEN];
    size_t n, m = 0;

    /* 16 hex digits are a key id, and can be a fingerprint without its
     * dashes too: the key id first */
    if (strlen(who) == 2 * FART_KEYID_LEN &&
        fart_hex_decode(who, id, sizeof(id)) == 0) {
        k = fart_keydb_find_id(&st->keydb, id);
        if (k)
            return k;
    }
    if (fart_fingerprint_norm(who, fp) == 0) {
        k = fart_keydb_find_fp(&st->keydb, fp);
        if (!k)
            errf(err, errlen, "no key with the fingerprint or the id %s",
                 who);
        return k;
    }
    n = fart_keydb_find_callsign(&st->keydb, who, hit, 8);
    if (n > 8)
        n = 8;
    k = NULL;
    for (size_t i = 0; i < n; i++) {
        if ((hit[i]->flags & not_flags) ||
            (only_flags && !(hit[i]->flags & only_flags)))
            continue;
        k = hit[i];
        m++;
    }
    if (m == 0) {
        errf(err, errlen, "no key of %s that this applies to (fartctl "
                          "keys)", who);
        return NULL;
    }
    if (m > 1) {
        errf(err, errlen, "%s has %zu keys: give the fingerprint", who, m);
        return NULL;
    }
    return k;
}

int fd_auth_trust(struct fd_station *st, const char *who, bool hotspot,
                  char *err, size_t errlen)
{
    /* by callsign: the key that is not verified yet, if there is one */
    const struct fart_known_key *k =
        key_resolve(st, who, FART_KEY_FLAG_HEARD | FART_KEY_FLAG_DENY, 0,
                    err, errlen);

    if (!k)
        k = key_resolve(st, who, 0, 0, err, errlen);
    struct fart_known_key c;
    char fp[FART_FP_TEXT_LEN];

    if (!st->cfg.known_keys[0]) {
        errf(err, errlen, "no known-keys file ([auth] known_keys)");
        return -1;
    }
    if (!k)
        return -1;
    c = *k;
    if (callsign_free(st, c.callsign, c.pub, err, errlen) != 0)
        return -1;
    c.flags &= ~(uint32_t)(FART_KEY_FLAG_HEARD | FART_KEY_FLAG_DENY);
    if (hotspot)
        c.flags |= FART_KEY_FLAG_HOTSPOT;
    if (key_write(st, c.callsign, c.pub, c.flags, false, err, errlen) != 0)
        return -1;
    fart_key_fingerprint(c.pub, fp);
    fd_log(FD_LOG_INFO, "key of %s, fingerprint %s: verified by the "
           "operator%s", c.callsign, fp, hotspot ? ", hotspot" : "");
    return 0;
}

/* The station of a callsign has a new key and the operator compared
 * its fingerprint: the key `who` becomes the verified key of
 * `callsign`, and the key that was verified so far gets the deny mark.
 * This is the one command that moves a callsign to another key, so it
 * is strict about what it takes:
 *
 *  - `who` is the fingerprint or the key id of a key that is in the
 *    file already (heard on the air), never a callsign.
 *  - `callsign` is the one that the operator saw next to the
 *    fingerprint and compared it for. The record of a heard key has the
 *    callsign of its first frame, and the station chooses what it sends
 *    later, so a key that was heard for another callsign is refused.
 *    Without this a station could send one frame as N0CALL, run under
 *    its own callsign, have the fingerprint confirmed there and so get
 *    the callsign N0CALL.
 *  - A denied key is not taken: the operator removes the mark with
 *    forget first.
 *
 * The new key takes the hotspot mark of the old one, because the
 * station keeps its role with a new key, and a hotspot of verified
 * clients whose key lost the mark would lock its clients out. Both
 * changes go to the file in one step and to the storage before the
 * answer (fart_keyfile_change() with sync), so the callsign is at no
 * time without a verified key: in verify-if-known every station may use
 * such a callsign. The old key stays in the file as denied. Its frames
 * are dropped, and when it is heard again (the old radio, a copy of the
 * old key file) it is no candidate for another replace. */
int fd_auth_replace(struct fd_station *st, const char *callsign,
                    const char *who, char *err, size_t errlen)
{
    const struct fart_known_key *k, *hit[8];
    struct fart_keyfile_change ch[9];
    struct fart_known_key c, old[8];
    char fp[FART_FP_TEXT_LEN], ofp[FART_FP_TEXT_LEN];
    uint8_t id[FART_KEYID_LEN];
    int64_t now = (int64_t)time(NULL);
    size_t n, nold = 0;
    bool hotspot = false;

    if (!st->cfg.known_keys[0]) {
        errf(err, errlen, "no known-keys file ([auth] known_keys)");
        return -1;
    }
    if (fart_fingerprint_norm(who, fp) != 0 &&
        !(strlen(who) == 2 * FART_KEYID_LEN &&
          fart_hex_decode(who, id, sizeof(id)) == 0)) {
        errf(err, errlen, "replace CALLSIGN FINGERPRINT: the new key by its "
             "fingerprint or its key id");
        return -1;
    }
    k = key_resolve(st, who, 0, 0, err, errlen);
    if (!k)
        return -1;
    fart_key_fingerprint(k->pub, fp);
    if (strcasecmp(k->callsign, callsign) != 0) {
        errf(err, errlen, "the key %s was heard with the callsign %s, not "
             "%s: nothing changed. If the station changed its callsign, "
             "forget this key and wait until it is heard again", fp,
             k->callsign, callsign);
        return -1;
    }
    if (key_verified(k)) {
        errf(err, errlen, "the key %s is verified already", fp);
        return -1;
    }
    if (k->flags & FART_KEY_FLAG_DENY) {
        errf(err, errlen, "the key %s is denied: forget it first, then it "
             "is heard again", fp);
        return -1;
    }
    c = *k;
    n = fart_keydb_find_callsign(&st->keydb, c.callsign, hit, 8);
    for (size_t i = 0; i < n && i < 8; i++)
        if (key_verified(hit[i]))
            old[nold++] = *hit[i];
    if (nold == 0) {
        errf(err, errlen, "%s has no verified key to replace (fartctl "
             "trust confirms a first key)", c.callsign);
        return -1;
    }
    for (size_t i = 0; i < nold; i++) {
        ch[i] = (struct fart_keyfile_change){
            .callsign = old[i].callsign, .pub = old[i].pub,
            .flags = FART_KEY_FLAG_DENY, .since = now,
        };
        hotspot |= (old[i].flags & FART_KEY_FLAG_HOTSPOT) != 0;
    }
    ch[nold] = (struct fart_keyfile_change){
        .callsign = c.callsign, .pub = c.pub, .since = now,
        .flags = hotspot ? FART_KEY_FLAG_HOTSPOT : 0,
    };
    if (fart_keyfile_change(st->cfg.known_keys, ch, nold + 1, true, err,
                            errlen) != 0)
        return -1;
    if (fd_auth_reload(st, err, errlen) != 0)
        return -1;
    fart_key_fingerprint(old[0].pub, ofp);
    fd_log(FD_LOG_WARN, "key of %s replaced by the operator: fingerprint "
           "%s is verified%s, the old key %s is denied", c.callsign, fp,
           hotspot ? ", hotspot" : "", ofp);
    return 0;
}

int fd_auth_deny(struct fd_station *st, const char *who, char *err,
                 size_t errlen)
{
    const struct fart_known_key *k = key_resolve(st, who, 0,
                                                 FART_KEY_FLAG_DENY, err,
                                                 errlen);
    struct fart_known_key c;
    char fp[FART_FP_TEXT_LEN];

    if (!k)
        return -1;
    c = *k;
    if (key_write(st, c.callsign, c.pub, FART_KEY_FLAG_DENY, false, err,
                  errlen) != 0)
        return -1;
    fart_key_fingerprint(c.pub, fp);
    fd_log(FD_LOG_INFO, "key of %s, fingerprint %s: denied", c.callsign, fp);
    return 0;
}

int fd_auth_forget(struct fd_station *st, const char *who, char *err,
                   size_t errlen)
{
    const struct fart_known_key *k = key_resolve(st, who, 0, 0, err, errlen);
    struct fart_known_key c;
    char fp[FART_FP_TEXT_LEN];

    if (!k)
        return -1;
    c = *k;
    if (key_write(st, c.callsign, c.pub, 0, true, err, errlen) != 0)
        return -1;
    fart_key_fingerprint(c.pub, fp);
    fd_log(FD_LOG_INFO, "key of %s, fingerprint %s: removed", c.callsign, fp);
    return 0;
}

int fd_auth_add(struct fd_station *st, const char *callsign,
                const char *pubhex, bool hotspot, char *err, size_t errlen)
{
    uint8_t pub[FART_PUBKEY_LEN];

    if (!st->cfg.known_keys[0]) {
        errf(err, errlen, "no known-keys file ([auth] known_keys)");
        return -1;
    }
    if (fart_hex_decode(pubhex, pub, sizeof(pub)) != 0) {
        errf(err, errlen, "a public key has 64 hex digits");
        return -1;
    }
    if (callsign_free(st, callsign, pub, err, errlen) != 0)
        return -1;
    return key_write(st, callsign, pub, hotspot ? FART_KEY_FLAG_HOTSPOT : 0,
                     false, err, errlen);
}

/* ------------------------------------------------------- replay state */

static uint64_t wall_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void fd_auth_state_load(struct fd_station *st)
{
    struct fart_mac_auth_ctr c[FART_MAC_AUTH_CTR_MAX];
    char line[128], name[40];
    uint64_t own = 0, v;
    size_t n = 0;
    FILE *f;

    st->auth_save_ms = fd_mono_ms() + STATE_SAVE_MS;
    if (!st->cfg.auth_state_file[0])
        return;
    f = fopen(st->cfg.auth_state_file, "r");
    if (!f) {
        if (errno != ENOENT)
            fd_log(FD_LOG_WARN, "auth.state_file %s: %s",
                   st->cfg.auth_state_file, strerror(errno));
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%39s %" SCNu64, name, &v) != 2)
            continue;
        if (!strcmp(name, "self"))
            own = v;
        else if (n < FART_MAC_AUTH_CTR_MAX &&
                 fart_hex_decode(name, c[n].key_id, FART_KEYID_LEN) == 0)
            c[n++].counter = v;
    }
    fclose(f);
    fart_mac_auth_restore(st->mac, own, c, n);
    fd_log(FD_LOG_INFO, "replay state: own counter above %" PRIu64 ", %zu "
           "keys (%s)", own, n, st->cfg.auth_state_file);
}

void fd_auth_state_save(struct fd_station *st, bool final)
{
    struct fart_mac_auth_ctr c[FART_MAC_AUTH_CTR_MAX];
    char tmp[FD_FILE_MAX + 8], id[2 * FART_KEYID_LEN + 1];
    uint64_t own;
    size_t n;
    FILE *f;

    if (!st->cfg.auth_state_file[0] || !st->mac)
        return;
    n = fart_mac_auth_counters(st->mac, &own, c, FART_MAC_AUTH_CTR_MAX);
    snprintf(tmp, sizeof(tmp), "%s.new", st->cfg.auth_state_file);
    f = fopen(tmp, "w");
    if (!f) {
        if (!st->auth_save_warned)
            fd_log(FD_LOG_WARN, "auth.state_file %s: %s", tmp,
                   strerror(errno));
        st->auth_save_warned = true;
        return;
    }
    /* A signing station that runs on uses about one counter per ms. */
    if (!final && own)
        own += 2u * (uint64_t)STATE_SAVE_MS;
    fprintf(f, "# fartd: replay state of the signed control frames\n"
               "self %" PRIu64 "\n", own);
    for (size_t i = 0; i < n; i++) {
        fart_hex_encode(c[i].key_id, FART_KEYID_LEN, id);
        fprintf(f, "%s %" PRIu64 "\n", id, c[i].counter);
    }
    if (fclose(f) != 0 || rename(tmp, st->cfg.auth_state_file) != 0) {
        if (!st->auth_save_warned)
            fd_log(FD_LOG_WARN, "auth.state_file %s: %s",
                   st->cfg.auth_state_file, strerror(errno));
        st->auth_save_warned = true;
        unlink(tmp);
    }
}

void fd_auth_step(struct fd_station *st)
{
    if (st->strangers_dirty)
        fd_auth_strangers_apply(st);
    if (fd_mono_ms() < st->auth_save_ms)
        return;
    st->auth_save_ms = fd_mono_ms() + STATE_SAVE_MS;
    /* the system clock may have been set since the start (GNSS) */
    fart_mac_set_wall_clock(st->mac, wall_ms());
    fd_auth_state_save(st, false);
}
