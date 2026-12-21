/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "backlight.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int fu_backlight_find(char *out, size_t len, const char *class_dir,
                      const char *dev)
{
    char want[96], path[PATH_MAX], link[PATH_MAX];
    DIR *d = opendir(class_dir);
    struct dirent *e;
    int rc = -1;

    if (!d)
        return -1;
    snprintf(want, sizeof(want), "/%s/", dev);
    while (rc < 0 && (e = readdir(d)) != NULL) {
        ssize_t n;

        if (strncmp(e->d_name, "pwmchip", 7))
            continue;
        snprintf(path, sizeof(path), "%s/%s", class_dir, e->d_name);
        n = readlink(path, link, sizeof(link) - 1);
        if (n <= 0)
            continue;
        link[n] = '\0';
        if (strstr(link, want)) {
            snprintf(out, len, "%s", path);
            rc = 0;
        }
    }
    closedir(d);
    return rc;
}

int fu_backlight_open(struct fu_backlight *b, const char *spec)
{
    static const char *const dev[FU_BL_OUTS] = { FU_BL_PWM_DEV,
                                                 FU_BL_KBD_DEV };
    const char *cls;

    memset(b, 0, sizeof(*b));
    b->state = -1;
    if (!spec || !spec[0])
        return -1;
    cls = !strcmp(spec, "auto") ? FU_BL_PWM_CLASS : spec;
    for (int i = 0; i < FU_BL_OUTS; i++) {
        b->out[i].channel = FU_BL_PWM_CHANNEL;
        if (fu_backlight_find(b->out[i].chip, sizeof(b->out[i].chip), cls,
                              dev[i]) != 0)
            b->out[i].chip[0] = '\0';
    }
    return b->out[FU_BL_LCD].chip[0] ? 0 : -1;
}

static int put(const char *dir, const char *name, long long v)
{
    char path[PATH_MAX], s[32];
    int fd, n, ok;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0)
        return -1;
    n = snprintf(s, sizeof(s), "%lld", v);
    ok = write(fd, s, (size_t)n) == n;
    return close(fd) == 0 && ok ? 0 : -1;
}

static int out_set(const struct fu_pwm_out *o, bool on)
{
    char pwm[PATH_MAX];
    struct stat sb;

    snprintf(pwm, sizeof(pwm), "%s/pwm%d", o->chip, o->channel);
    if (stat(pwm, &sb) != 0 &&
        (put(o->chip, "export", o->channel) != 0 || stat(pwm, &sb) != 0))
        return -1;
    /* the period first: the duty may not exceed it */
    if (put(pwm, "period", FU_BL_PERIOD_NS) != 0 ||
        put(pwm, "duty_cycle", on ? FU_BL_PERIOD_NS : 0) != 0 ||
        put(pwm, "enable", 1) != 0)
        return -1;
    return 0;
}

bool fu_backlight_dark(const struct fu_backlight *b)
{
    const struct fu_pwm_out *o = &b->out[FU_BL_LCD];
    char path[PATH_MAX];
    long long duty = -1;
    FILE *f;

    if (!o->chip[0])
        return false;
    snprintf(path, sizeof(path), "%s/pwm%d/duty_cycle", o->chip, o->channel);
    f = fopen(path, "r");
    if (!f)
        return false;
    if (fscanf(f, "%lld", &duty) != 1)
        duty = -1;
    fclose(f);
    return duty == 0;
}

int fu_backlight_set(struct fu_backlight *b, bool on)
{
    int rc = 0;

    if (!b->out[FU_BL_LCD].chip[0])
        return -1;
    for (int i = 0; i < FU_BL_OUTS; i++)
        if (b->out[i].chip[0] && out_set(&b->out[i], on) != 0)
            rc = -1;
    if (rc == 0)
        b->state = on;
    return rc;
}
