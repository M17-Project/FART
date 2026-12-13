/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The TX level over a restart ([txpower] index = last).
 *
 *   [txpower] index = last       the start level is the level chosen
 *                                last ("txpower N", "txpower next"),
 *                                stored in level_file; without a file
 *                                level 0.
 *   [txpower] level_file = PATH  where it is kept.
 *
 * The configuration of this start decides what may be used: a stored
 * level that pa_allow or pa_max_drive_db do not allow any more gives the
 * highest allowed level at or below its power (fd_txpower_pick_start()),
 * and the log says why. The file keeps the choice of the operator: it is
 * written only when the operator chooses a level, never by the start or
 * by a calibration, so the level comes back when the limit is raised
 * again. A numeric index never reads or writes the file, so the tools
 * that make their own fartd.ini with an index (field test, PA tests)
 * are not affected.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "station.h"

/* "index=N", "name=NAME" and "dbm=D", one per line; '#' lines are
 * comments. 0 when the file has a level (a part of it may be missing:
 * idx -1, name "", dbm NAN), -1 without a file or level. */
int fd_level_file_read(const char *path, int *idx, char *name,
                       size_t namelen, double *dbm)
{
    char line[128];
    bool any = false;
    FILE *f;

    *idx = -1;
    *dbm = NAN;
    if (namelen)
        name[0] = '\0';
    if (!path || !path[0] || (f = fopen(path, "r")) == NULL)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        char *end;

        line[strcspn(line, "\r\n")] = '\0';
        if (!strncmp(line, "index=", 6)) {
            long v = strtol(line + 6, &end, 10);

            if (end != line + 6 && !*end && v >= 0 && v < FD_TXLEVELS_MAX) {
                *idx = (int)v;
                any = true;
            }
        } else if (!strncmp(line, "name=", 5) && line[5]) {
            snprintf(name, namelen, "%s", line + 5);
            any = true;
        } else if (!strncmp(line, "dbm=", 4)) {
            double v = strtod(line + 4, &end);

            if (end != line + 4 && !*end && isfinite(v)) {
                *dbm = v;
                any = true;
            }
        }
    }
    fclose(f);
    return any ? 0 : -1;
}

/* Through a temporary file, fsync and rename: a power cut leaves the old
 * file or the new one, never a part. */
int fd_level_file_write(const char *path, unsigned idx,
                        const struct fd_txlevel *l)
{
    char tmp[FD_FILE_MAX + 8], buf[256];
    int fd, n, rc = 0;

    if (!path || !path[0])
        return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    n = snprintf(buf, sizeof(buf),
                 "# TX level of fartd chosen last, see [txpower] level_file\n"
                 "index=%u\nname=%s\ndbm=%.1f\n", idx, l->name, l->dbm);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    if (write(fd, buf, (size_t)n) != n || fsync(fd) != 0)
        rc = -1;
    if (close(fd) != 0)
        rc = -1;
    if (rc == 0 && rename(tmp, path) != 0)
        rc = -1;
    if (rc != 0) {
        int e = errno;

        unlink(tmp);
        errno = e;
    }
    return rc;
}

unsigned fd_txlevel_start(struct fd_station *st)
{
    const struct fd_config *c = &st->cfg;
    char name[32], why[200];
    double dbm;
    int idx, pick;
    bool limited;

    if (!c->txpower_last) {
        st->txstart_source = "config";
        return c->txpower_index;
    }
    if (fd_level_file_read(c->level_file, &idx, name, sizeof(name),
                           &dbm) != 0) {
        idx = -1;
        name[0] = '\0';
        dbm = NAN;
    }
    pick = fd_txpower_pick_start(st->txlevel, (int)st->ntxlevel, c, idx,
                                 name, dbm, why, sizeof(why), &limited);
    if (pick < 0)
        pick = 0;      /* no level allowed: fd_txpower_set() says so */
    st->txstart_source = limited ? "limited" : isfinite(dbm) || name[0] ||
                         idx >= 0 ? "stored" : "default";
    if (limited)
        fd_log(FD_LOG_WARN, "txpower: %s (level_file %s)", why,
               c->level_file);
    else
        fd_log(FD_LOG_INFO, "txpower: start level %d %s (%s)", pick,
               st->txlevel[pick].name, why[0] ? why : "nothing stored");
    return (unsigned)pick;
}

void fd_txlevel_store(struct fd_station *st)
{
    const struct fd_config *c = &st->cfg;

    if (!c->txpower_last || !c->level_file[0] || st->txidx >= st->ntxlevel)
        return;
    if (fd_level_file_write(c->level_file, st->txidx,
                            &st->txlevel[st->txidx]) != 0)
        fd_log(FD_LOG_WARN, "level_file %s: %s", c->level_file,
               strerror(errno));
}
