/* SPDX-License-Identifier: GPL-3.0-or-later */
/* I/Q recordings and snapshots of fartd. See rec.h. */
#define _GNU_SOURCE
#include <complex.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>

#include "log.h"
#include "rec.h"

#define SUFFIX ".sigmf-data"

static int16_t to_s16(float v)
{
    float s = v * 32767.0f;

    if (!(s == s))
        return 0;
    if (s > 32767.0f)
        return 32767;
    if (s < -32768.0f)
        return -32768;
    return (int16_t)lrintf(s);
}

static void now_iso(char *buf, size_t len, char *stamp, size_t slen)
{
    struct timeval tv;
    struct tm tm;
    char t[24];

    gettimeofday(&tv, NULL);
    gmtime_r(&tv.tv_sec, &tm);
    strftime(t, sizeof(t), "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(buf, len, "%.19s.%03dZ", t, (int)(tv.tv_usec / 1000) % 1000);
    if (stamp)
        strftime(stamp, slen, "%Y%m%dT%H%M%SZ", &tm);
}

/* SigMF data in the directory. */
static void scan_dir(struct fd_rec *r)
{
    DIR *d;
    struct dirent *e;
    size_t sl = strlen(SUFFIX);

    r->used = 0;
    r->files = 0;
    if (!r->dir[0] || !(d = opendir(r->dir)))
        return;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        char p[sizeof(r->dir) + sizeof(e->d_name) + 2];
        struct stat sb;

        if (n <= sl || strcmp(e->d_name + n - sl, SUFFIX))
            continue;
        if ((size_t)snprintf(p, sizeof(p), "%s/%s", r->dir, e->d_name) >=
            sizeof(p))
            continue;
        if (stat(p, &sb) == 0 && S_ISREG(sb.st_mode)) {
            r->used += (uint64_t)sb.st_size;
            r->files++;
        }
    }
    closedir(d);
}

void fd_rec_init(struct fd_rec *r, const char *dir, uint32_t budget_mb)
{
    memset(r, 0, sizeof(*r));
    snprintf(r->dir, sizeof(r->dir), "%s", dir ? dir : "");
    r->budget = (uint64_t)budget_mb << 20;
    scan_dir(r);
}

static void file_close(struct fd_rec *r, struct fd_rec_file *f);

void fd_rec_free(struct fd_rec *r)
{
    fd_rec_stop(r);
    if (r->snap.f)
        file_close(r, &r->snap);
    free(r->ring);
    r->ring = NULL;
    r->ring_len = 0;
}

int fd_rec_ring(struct fd_rec *r, uint32_t rate)
{
    uint32_t len = (uint32_t)((uint64_t)rate * FD_REC_RING_MS / 1000u);

    if (r->snap.f)
        file_close(r, &r->snap);
    r->snap_left = 0;
    free(r->ring);
    r->ring = NULL;
    r->ring_len = 0;
    r->ring_total = 0;
    if (!rate)
        return 0;
    r->ring = calloc((size_t)len * 2, sizeof(*r->ring));
    if (!r->ring)
        return -1;
    r->ring_len = len;
    return 0;
}

double fd_rec_left_s(const struct fd_rec *r, uint32_t rate)
{
    struct statvfs vf;
    double room, disk;

    if (!r->dir[0] || !rate)
        return 0.0;
    room = r->budget > r->used ? (double)(r->budget - r->used) : 0.0;
    if (statvfs(r->dir, &vf) == 0) {
        disk = (double)vf.f_bavail * vf.f_frsize -
               (double)FD_REC_RESERVE_MB * 1048576.0;
        if (disk < room)
            room = disk > 0.0 ? disk : 0.0;
    }
    return room / (4.0 * rate);
}

/* JSON string with the few characters that need an escape. */
static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\')
            fprintf(f, "\\%c", *s);
        else if ((unsigned char)*s < 0x20)
            fprintf(f, "\\u%04x", (unsigned char)*s);
        else
            fputc(*s, f);
    }
    fputc('"', f);
}

/* A number or null for NAN (JSON has no NaN). */
static void json_num(FILE *f, double v, const char *fmt)
{
    if (isfinite(v))
        fprintf(f, fmt, v);
    else
        fputs("null", f);
}

/* The .sigmf-meta file next to the data file. */
static void meta_write(const struct fd_rec_file *rf)
{
    char path[FD_REC_PATH_MAX + 8], tmp[FD_REC_PATH_MAX + 16];
    const struct fd_rec_meta *m = &rf->meta;
    size_t n = strlen(rf->path) - strlen(SUFFIX);
    FILE *f;

    if ((size_t)snprintf(path, sizeof(path), "%.*s.sigmf-meta", (int)n,
                         rf->path) >= sizeof(path) ||
        (size_t)snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= sizeof(tmp))
        return;            /* both have room for rf->path and more */
    f = fopen(tmp, "w");
    if (!f) {
        fd_log(FD_LOG_WARN, "rec: %s: %s", tmp, strerror(errno));
        return;
    }
    fprintf(f, "{\n  \"global\": {\n    \"core:datatype\": \"ci16_le\",\n");
    fprintf(f, "    \"core:sample_rate\": %u,\n", m->rate);
    fprintf(f, "    \"fart:clock_rate\": %u,\n",
            m->clock_rate ? m->clock_rate : m->rate);
    fprintf(f, "    \"core:version\": \"1.0.0\",\n");
    fprintf(f, "    \"core:recorder\": ");
    json_str(f, m->version[0] ? m->version : "fartd");
    fprintf(f, ",\n    \"core:description\": ");
    json_str(f, rf->label);
    fprintf(f, ",\n    \"fart:trigger\": ");
    json_str(f, rf->trigger);
    fprintf(f, ",\n    \"fart:callsign\": ");
    json_str(f, m->callsign);
    fprintf(f, ",\n    \"fart:profile\": %u,\n    \"fart:profile_name\": ",
            m->profile);
    json_str(f, m->profile_name);
    fprintf(f, ",\n    \"fart:home_hz\": %.0f,\n", m->home_hz);
    fprintf(f, "    \"fart:freq_corr_hz\": %.0f,\n", m->corr_hz);
    fprintf(f, "    \"fart:rx_lna_db\": %d,\n    \"fart:rx_pga_db\": %d,\n",
            m->lna_db, m->pga_db);
    fprintf(f, "    \"fart:busy_share_pct\": ");
    json_num(f, m->share_pct, "%.1f");
    fprintf(f, ",\n    \"fart:busy_carrier_db\": ");
    json_num(f, m->carrier_db, "%.1f");
    fprintf(f, ",\n    \"fart:floor_dbfs\": ");
    json_num(f, m->floor_dbfs, "%.1f");
    fprintf(f, ",\n    \"fart:samples\": %llu\n  },\n  \"captures\": [",
            (unsigned long long)rf->samples);
    for (unsigned i = 0; i < rf->ncap; i++) {
        const struct fd_rec_capture *c = &rf->cap[i];

        fprintf(f, "%s\n    {\"core:sample_start\": %llu, "
                "\"core:frequency\": %.0f, \"core:datetime\": \"%s\", "
                "\"fart:scan\": %s, \"fart:att1_db\": ", i ? "," : "",
                (unsigned long long)c->sample, c->center_hz, c->datetime,
                c->scan ? "true" : "false");
        json_num(f, c->att1_db >= 0.0 ? c->att1_db : NAN, "%.1f");
        fprintf(f, ", \"fart:att2_db\": ");
        json_num(f, c->att2_db >= 0.0 ? c->att2_db : NAN, "%.1f");
        if (c->index_set)
            fprintf(f, ", \"fart:sample_index\": %llu",
                    (unsigned long long)c->index);
        fprintf(f, "}");
    }
    fprintf(f, "\n  ],\n  \"annotations\": []\n}\n");
    if (fclose(f) != 0 || rename(tmp, path) != 0)
        fd_log(FD_LOG_WARN, "rec: %s: %s", path, strerror(errno));
}

static void label_clean(char *dst, size_t len, const char *src)
{
    size_t o = 0;

    for (; src && *src && o + 1 < len; src++) {
        char c = *src;

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_')
            dst[o++] = c;
    }
    dst[o] = '\0';
}

static int file_open(struct fd_rec *r, struct fd_rec_file *rf,
                     const char *label, const char *trigger,
                     const struct fd_rec_meta *m, char *err, size_t errlen)
{
    char stamp[24], iso[32];

    if (!r->dir[0]) {
        snprintf(err, errlen, "rec: no [rec] dir");
        return -1;
    }
    if (mkdir(r->dir, 0755) != 0 && errno != EEXIST) {
        snprintf(err, errlen, "rec: %s: %s", r->dir, strerror(errno));
        return -1;
    }
    scan_dir(r);
    if (r->used >= r->budget) {
        snprintf(err, errlen, "rec: budget of %llu MB used",
                 (unsigned long long)(r->budget >> 20));
        return -1;
    }
    memset(rf, 0, sizeof(*rf));
    rf->meta = *m;
    label_clean(rf->label, sizeof(rf->label), label);
    snprintf(rf->trigger, sizeof(rf->trigger), "%s", trigger);
    now_iso(iso, sizeof(iso), stamp, sizeof(stamp));
    /* two recordings in one second get -2, -3, ... */
    for (unsigned i = 1; i < 100; i++) {
        char nr[8] = "";

        if (i > 1)
            snprintf(nr, sizeof(nr), "-%u", i);
        if ((size_t)snprintf(rf->path, sizeof(rf->path),
                             "%s/%s-%.0f%s%s%s" SUFFIX, r->dir, stamp,
                             m->center_hz, rf->label[0] ? "-" : "",
                             rf->label, nr) >= sizeof(rf->path)) {
            snprintf(err, errlen, "rec: the path in %s is too long", r->dir);
            return -1;
        }
        rf->f = fopen(rf->path, "wbx");
        if (rf->f || errno != EEXIST)
            break;
    }
    if (!rf->f) {
        snprintf(err, errlen, "rec: %s: %s", rf->path, strerror(errno));
        return -1;
    }
    setvbuf(rf->f, NULL, _IOFBF, 1 << 18);
    rf->cap[0].sample = 0;
    rf->cap[0].center_hz = m->center_hz;
    rf->cap[0].scan = m->scan;
    rf->cap[0].att1_db = m->att1_db;
    rf->cap[0].att2_db = m->att2_db;
    snprintf(rf->cap[0].datetime, sizeof(rf->cap[0].datetime), "%s", iso);
    rf->ncap = 1;
    r->files++;
    /* the description now, so that a recording cut by a crash has one */
    meta_write(rf);
    return 0;
}

static void file_close(struct fd_rec *r, struct fd_rec_file *rf)
{
    if (!rf->f)
        return;
    if (fclose(rf->f) != 0)
        fd_log(FD_LOG_WARN, "rec: %s: %s", rf->path, strerror(errno));
    rf->f = NULL;
    meta_write(rf);
    (void)r;
}

static void file_write(struct fd_rec *r, struct fd_rec_file *rf,
                       const int16_t *iq, uint32_t n)
{
    uint64_t room = r->budget > r->used ? (r->budget - r->used) / 4 : 0;

    if (!rf->f)
        return;
    if (n > room) {
        n = (uint32_t)room;
        rf->full = true;
    }
    if (n && fwrite(iq, 4, n, rf->f) != n) {
        fd_log(FD_LOG_WARN, "rec: %s: %s, stopped", rf->path,
               strerror(errno));
        rf->full = true;
    }
    rf->samples += n;
    r->used += 4ull * n;
    if (rf->full) {
        fd_log(FD_LOG_WARN, "rec: %s: budget of %llu MB reached, stopped",
               rf->path, (unsigned long long)(r->budget >> 20));
        file_close(r, rf);
    }
}

int fd_rec_start(struct fd_rec *r, const char *label,
                 const struct fd_rec_meta *m, char *err, size_t errlen)
{
    fd_rec_stop(r);
    if (file_open(r, &r->man, label, "manual", m, err, errlen) != 0)
        return -1;
    snprintf(r->last_path, sizeof(r->last_path), "%s", r->man.path);
    fd_log(FD_LOG_INFO, "rec: %s, %u samples per second", r->man.path,
           m->rate);
    return 0;
}

void fd_rec_stop(struct fd_rec *r)
{
    if (!r->man.f)
        return;
    file_close(r, &r->man);
    fd_log(FD_LOG_INFO, "rec: %s closed, %.1f s", r->man.path,
           (double)r->man.samples / (r->man.meta.rate ? r->man.meta.rate : 1));
}

int fd_rec_snapshot(struct fd_rec *r, const char *label,
                    const struct fd_rec_meta *m, char *err, size_t errlen)
{
    uint64_t pre;

    if (!r->ring) {
        snprintf(err, errlen, "rec: no snapshot ring");
        return -1;
    }
    if (r->snap.f) {
        r->snap_skipped++;
        snprintf(err, errlen, "rec: a snapshot is being written");
        return -1;
    }
    if (file_open(r, &r->snap, label, "busy", m, err, errlen) != 0) {
        r->snap_skipped++;
        return -1;
    }
    pre = (uint64_t)m->rate * FD_REC_PRE_MS / 1000u;
    if (pre > r->ring_total)
        pre = r->ring_total;
    r->snap_read = r->ring_total - pre;
    /* the ring holds no index of its own: continuous up to its end */
    if (r->ring_total && m->rate) {
        uint32_t cr = m->clock_rate ? m->clock_rate : m->rate;
        r->snap.cap[0].index = r->ring_end_index -
            (uint64_t)((double)pre * cr / m->rate + 0.5);
        r->snap.cap[0].index_set = true;
        r->snap.next_index = r->snap.cap[0].index;
    }
    r->snap_left = pre + (uint64_t)m->rate * FD_REC_POST_MS / 1000u;
    r->snapshots++;
    snprintf(r->snap_last, sizeof(r->snap_last), "%s", r->snap.path);
    fd_log(FD_LOG_INFO, "rec: snapshot %s", r->snap.path);
    return 0;
}

static void cap_add(struct fd_rec_file *rf, double center_hz, bool scan,
                    double a1, double a2)
{
    struct fd_rec_capture *c;
    bool idx;

    if (!rf->f || rf->ncap >= FD_REC_CAPTURES)
        return;
    c = &rf->cap[rf->ncap - 1];
    /* the next sample continues the index of the last block */
    idx = c->index_set;
    if (c->sample == rf->samples)
        rf->ncap--;           /* nothing recorded since the last one */
    c = &rf->cap[rf->ncap++];
    c->sample = rf->samples;
    c->index = rf->next_index;
    c->index_set = idx;
    c->center_hz = center_hz;
    c->scan = scan;
    c->att1_db = a1;
    c->att2_db = a2;
    now_iso(c->datetime, sizeof(c->datetime), NULL, 0);
}

/* The block at index0 follows the last one, or starts a segment. */
static void cap_index(struct fd_rec_file *rf, uint64_t index0,
                      uint64_t index1)
{
    struct fd_rec_capture *c;

    if (!rf->f)
        return;
    c = &rf->cap[rf->ncap - 1];
    if (!c->index_set && c->sample == rf->samples) {
        c->index = index0;    /* the first block of the segment */
        c->index_set = true;
    } else if (rf->next_index != index0) {
        cap_add(rf, c->center_hz, c->scan, c->att1_db, c->att2_db);
        c = &rf->cap[rf->ncap - 1];
        c->index = index0;
        c->index_set = true;
    }
    rf->next_index = index1;
}

void fd_rec_retune(struct fd_rec *r, double center_hz, bool scan,
                   double att1_db, double att2_db)
{
    cap_add(&r->man, center_hz, scan, att1_db, att2_db);
    cap_add(&r->snap, center_hz, scan, att1_db, att2_db);
    /* a snapshot writes from the ring behind the stream: no index for
     * its later segments */
    if (r->snap.f && r->snap.ncap > 1)
        r->snap.cap[r->snap.ncap - 1].index_set = false;
}

/* The snapshot from the ring: at most FD_REC_DRAIN blocks per call. */
static void snap_drain(struct fd_rec *r, uint32_t n)
{
    uint64_t lim = (uint64_t)n * FD_REC_DRAIN;

    while (r->snap.f && r->snap_left && r->snap_read < r->ring_total && lim) {
        uint32_t pos = (uint32_t)(r->snap_read % r->ring_len);
        uint64_t k = r->ring_total - r->snap_read;

        if (k > r->ring_len - pos)
            k = r->ring_len - pos;
        if (k > r->snap_left)
            k = r->snap_left;
        if (k > lim)
            k = lim;
        file_write(r, &r->snap, r->ring + 2u * pos, (uint32_t)k);
        r->snap_read += k;
        r->snap_left -= k;
        lim -= k;
    }
    if (r->snap.f && !r->snap_left) {
        file_close(r, &r->snap);
        fd_log(FD_LOG_INFO, "rec: snapshot %s written, %.1f s", r->snap.path,
               (double)r->snap.samples / r->snap.meta.rate);
    }
}

void fd_rec_block(struct fd_rec *r, const fart_cf32_t *x, uint32_t n,
                  bool blanked, uint64_t index0, uint64_t index1)
{
    int16_t buf[2 * 256];

    if (!r->man.f && !r->ring)
        return;
    cap_index(&r->man, index0, index1);
    r->ring_end_index = index1;
    for (uint32_t i = 0; i < n;) {
        uint32_t k = n - i < 256 ? n - i : 256;

        for (uint32_t j = 0; j < k; j++) {
            buf[2 * j] = blanked ? 0 : to_s16(crealf(x[i + j]));
            buf[2 * j + 1] = blanked ? 0 : to_s16(cimagf(x[i + j]));
        }
        if (r->man.f)
            file_write(r, &r->man, buf, k);
        if (r->ring) {
            for (uint32_t j = 0; j < k; j++) {
                uint32_t pos = (uint32_t)(r->ring_total % r->ring_len);

                r->ring[2 * pos] = buf[2 * j];
                r->ring[2 * pos + 1] = buf[2 * j + 1];
                r->ring_total++;
            }
            /* a snapshot that fell behind the ring lost its oldest part */
            if (r->snap.f && r->ring_total - r->snap_read > r->ring_len) {
                uint64_t lost = r->ring_total - r->snap_read - r->ring_len;

                r->snap_read += lost;
                r->snap_left = r->snap_left > lost ? r->snap_left - lost : 0;
            }
        }
        i += k;
    }
    if (r->snap.f)
        snap_drain(r, n);
}
