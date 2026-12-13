/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * I/Q recordings of fartd (rec.h) in a directory of the test: a manual
 * recording with a retune in it, a snapshot with the second before the
 * trigger, the budget, the description, the station sample index of
 * each segment and a new segment at a jump of the index. The descriptions are read by the
 * JSON parser of Python.
 */
#define _GNU_SOURCE
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rec.h"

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

#define RATE 62500u
#define L    64u
/* station sample index of block k; jump samples lost after block 1599 */
#define IDX(k) ((uint64_t)(k) * L + ((k) >= 1600 ? jump : 0))
static uint64_t jump;

static long fsize(const char *p)
{
    struct stat sb;

    return stat(p, &sb) == 0 ? (long)sb.st_size : -1;
}

static char *slurp(const char *p)
{
    FILE *f = fopen(p, "r");
    static char buf[16384];
    size_t n;

    if (!f)
        return NULL;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void meta_path(const char *data, char *out, size_t len)
{
    snprintf(out, len, "%.*s.sigmf-meta",
             (int)(strlen(data) - strlen(".sigmf-data")), data);
}

/* The description is valid JSON with the SigMF core keys. */
static void json_ok(const char *mp)
{
    char cmd[700];

    snprintf(cmd, sizeof(cmd), "python3 -c 'import json, sys; "
             "d = json.load(open(sys.argv[1])); "
             "assert d[\"global\"][\"core:datatype\"] == \"ci16_le\"; "
             "assert d[\"captures\"]' '%s'", mp);
    CHECK(system(cmd) == 0, "%s is not valid SigMF JSON", mp);
}

static void meta(struct fd_rec_meta *m, double hz)
{
    memset(m, 0, sizeof(*m));
    m->rate = RATE;
    m->clock_rate = RATE;
    m->center_hz = hz;
    m->home_hz = 437e6;
    m->profile = 1;
    snprintf(m->profile_name, sizeof(m->profile_name), "gmsk-n");
    m->att1_db = m->att2_db = 0.0;
    m->lna_db = m->pga_db = -1;
    snprintf(m->callsign, sizeof(m->callsign), "N0CALL");
    snprintf(m->version, sizeof(m->version), "fartd test");
    m->share_pct = m->carrier_db = m->floor_dbfs = NAN;
}

/* block k: sample i has the value k + i / 1000 in I, so the order of the
 * file can be checked */
static void block(fart_cf32_t *x, unsigned k)
{
    for (unsigned i = 0; i < L; i++)
        x[i] = (float)((k % 30000) / 32767.0) + I * 0.0f;
}

int main(void)
{
    char dir[] = "/tmp/fart-rec-XXXXXX", mp[512], data[FD_REC_PATH_MAX];
    static struct fd_rec r;
    struct fd_rec_meta m;
    fart_cf32_t x[L];
    char err[200], *txt;
    unsigned k = 0;
    FILE *f;
    int16_t s[2];

    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    /* recordings off without a directory */
    fd_rec_init(&r, "", 200);
    meta(&m, 437e6);
    CHECK(fd_rec_start(&r, "x", &m, err, sizeof(err)) != 0 &&
          strstr(err, "no [rec] dir"), "no dir: %s", err);
    CHECK(fd_rec_left_s(&r, RATE) == 0.0, "left without dir");
    fd_rec_free(&r);

    /* a manual recording of 2 s with a retune after 1 s */
    fd_rec_init(&r, dir, 200);
    CHECK(r.files == 0 && r.used == 0, "empty dir");
    CHECK(fd_rec_left_s(&r, RATE) > 100.0, "left %.0f s",
          fd_rec_left_s(&r, RATE));
    CHECK(fd_rec_start(&r, "water fall!", &m, err, sizeof(err)) == 0,
          "start: %s", err);
    CHECK(strstr(r.man.path, "-437000000-waterfall.sigmf-data") != NULL,
          "name %s", r.man.path);
    for (; k < RATE / L; k++) {
        block(x, k);
        fd_rec_block(&r, x, L, false, IDX(k), IDX(k) + L);
    }
    fd_rec_retune(&r, 437.025e6, true, 10.0, 0.0);
    jump = 1000;    /* the radio lost 1000 samples before block 1600 */
    for (; k < 2 * (RATE / L); k++) {
        block(x, k);
        /* one blanked block: zeros */
        fd_rec_block(&r, x, L, k == 1500, IDX(k), IDX(k) + L);
    }
    jump = 0;
    snprintf(data, sizeof(data), "%s", r.man.path);
    fd_rec_stop(&r);
    CHECK(fsize(data) == 2L * (RATE / L) * L * 4, "size %ld", fsize(data));
    f = fopen(data, "rb");
    if (f) {
        fseek(f, 4L * 1500 * L, SEEK_SET);
        CHECK(fread(s, 2, 2, f) == 2 && s[0] == 0, "blanked block zero");
        fseek(f, 4L * 1501 * L, SEEK_SET);
        CHECK(fread(s, 2, 2, f) == 2 && s[0] == 1501, "block 1501: %d", s[0]);
        fclose(f);
    }
    meta_path(data, mp, sizeof(mp));
    txt = slurp(mp);
    CHECK(txt && strstr(txt, "\"core:datatype\": \"ci16_le\"") &&
          strstr(txt, "\"core:sample_rate\": 62500") &&
          strstr(txt, "\"core:sample_start\": 0, \"core:frequency\": 437000000") &&
          strstr(txt, "\"core:sample_start\": 62464, \"core:frequency\": 437025000") &&
          strstr(txt, "\"fart:clock_rate\": 62500") &&
          strstr(txt, "\"fart:att2_db\": 0.0, \"fart:sample_index\": 0}") &&
          strstr(txt, "\"fart:sample_index\": 62464}") &&
          strstr(txt, "\"core:sample_start\": 102400, \"core:frequency\": 437025000") &&
          strstr(txt, "\"fart:sample_index\": 103400}") &&
          strstr(txt, "\"fart:scan\": true, \"fart:att1_db\": 10.0") &&
          strstr(txt, "\"fart:busy_share_pct\": null") &&
          strstr(txt, "\"fart:trigger\": \"manual\""),
          "description:\n%s", txt ? txt : "(none)");
    json_ok(mp);

    /* a snapshot: one second before the trigger and two after */
    CHECK(fd_rec_ring(&r, RATE) == 0, "ring");
    k = 0;
    for (; k < 2 * (RATE / L); k++) {
        block(x, k);
        fd_rec_block(&r, x, L, false, IDX(k), IDX(k) + L);
    }
    meta(&m, 437e6);
    CHECK(fd_rec_snapshot(&r, "busy", &m, err, sizeof(err)) == 0,
          "snapshot: %s", err);
    CHECK(fd_rec_snapshot(&r, "busy", &m, err, sizeof(err)) != 0 &&
          r.snap_skipped == 1, "a second one while it is written");
    snprintf(data, sizeof(data), "%s", r.snap_last);
    for (unsigned j = 0; j < 3 * (RATE / L); j++, k++) {
        block(x, k);
        fd_rec_block(&r, x, L, false, IDX(k), IDX(k) + L);
    }
    CHECK(!r.snap.f && r.snapshots == 1, "snapshot closed");
    CHECK(fsize(data) == 4L * 3 * RATE, "snapshot size %ld, want %ld",
          fsize(data), 4L * 3 * RATE);
    f = fopen(data, "rb");
    if (f) {
        /* the first sample is one second before the trigger: block
         * 2 * 976 - 976.5625, the middle of block 975 */
        CHECK(fread(s, 2, 2, f) == 2 && s[0] == 975, "first block %d", s[0]);
        fseek(f, 4L * RATE, SEEK_SET);      /* the trigger */
        CHECK(fread(s, 2, 2, f) == 2 && s[0] == 1952, "trigger block %d",
              s[0]);
        fclose(f);
    }
    meta_path(data, mp, sizeof(mp));
    txt = slurp(mp);
    CHECK(txt && strstr(txt, "\"fart:trigger\": \"busy\"") &&
          strstr(txt, "\"fart:samples\": 187500") &&
          /* one second before the trigger at index 1952 * 64 */
          strstr(txt, "\"fart:sample_index\": 62428}"), "snapshot description:\n%s",
          txt ? txt : "(none)");
    json_ok(mp);
    fd_rec_free(&r);

    /* the budget: 1 MB, the directory holds 1.25 MB already */
    fd_rec_init(&r, dir, 1);
    CHECK(r.files == 2 && r.used > (1u << 20), "files %u, used %llu",
          r.files, (unsigned long long)r.used);
    CHECK(fd_rec_start(&r, "", &m, err, sizeof(err)) != 0 &&
          strstr(err, "budget"), "budget: %s", err);
    CHECK(fd_rec_left_s(&r, RATE) == 0.0, "nothing left");
    fd_rec_free(&r);
    fd_rec_init(&r, dir, 3);
    CHECK(fd_rec_start(&r, "full", &m, err, sizeof(err)) == 0, "start: %s",
          err);
    snprintf(data, sizeof(data), "%s", r.man.path);
    for (unsigned j = 0; j < 10 * (RATE / L); j++) {
        block(x, j);
        fd_rec_block(&r, x, L, false, IDX(j), IDX(j) + L);
    }
    CHECK(!r.man.f && r.man.full, "stopped at the budget");
    CHECK(r.used == 3u << 20, "used %llu", (unsigned long long)r.used);
    fd_rec_free(&r);

    {
        char cmd[600];

        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
        if (system(cmd) != 0)
            fprintf(stderr, "could not remove %s\n", dir);
    }
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    else
        printf("rec: ok\n");
    return failures ? 1 : 0;
}
