/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

/* Skip a string starting at '"'. Returns the char after the closing quote. */
static const char *skip_string(const char *p)
{
    for (p++; *p && *p != '"'; p++)
        if (*p == '\\' && p[1])
            p++;
    return *p == '"' ? p + 1 : NULL;
}

static const char *skip_value(const char *p, int depth)
{
    p = ws(p);
    if (depth > 32)
        return NULL;
    if (*p == '"')
        return skip_string(p);
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        p = ws(p + 1);
        if (*p == close)
            return p + 1;
        for (;;) {
            if (close == '}') {
                if (*p != '"' || !(p = skip_string(p)))
                    return NULL;
                p = ws(p);
                if (*p++ != ':')
                    return NULL;
            }
            if (!(p = skip_value(p, depth + 1)))
                return NULL;
            p = ws(p);
            if (*p == ',') {
                p = ws(p + 1);
                continue;
            }
            return *p == close ? p + 1 : NULL;
        }
    }
    /* number, true, false, null */
    if (!*p)
        return NULL;
    while (*p && !strchr(",}] \t\r\n", *p))
        p++;
    return p;
}

/* Find the value of path in the object at p. Returns its first char. */
static const char *find(const char *p, const char *path)
{
    const char *dot = strchr(path, '.');
    size_t klen = dot ? (size_t)(dot - path) : strlen(path);

    p = ws(p);
    if (*p != '{')
        return NULL;
    p = ws(p + 1);
    while (*p == '"') {
        const char *ks = p + 1, *ke = skip_string(p);
        if (!ke)
            return NULL;
        p = ws(ke);
        if (*p++ != ':')
            return NULL;
        p = ws(p);
        if ((size_t)(ke - 1 - ks) == klen && !strncmp(ks, path, klen))
            return dot ? find(p, dot + 1) : p;
        if (!(p = skip_value(p, 0)))
            return NULL;
        p = ws(p);
        if (*p != ',')
            return NULL;
        p = ws(p + 1);
    }
    return NULL;
}

int fu_json_number(const char *json, const char *path, double *out)
{
    const char *v = find(json, path);
    char *end;
    double d;

    if (!v || !(*v == '-' || (*v >= '0' && *v <= '9')))
        return 0;
    d = strtod(v, &end);
    if (end == v)
        return 0;
    *out = d;
    return 1;
}

int fu_json_bool(const char *json, const char *path, bool *out)
{
    const char *v = find(json, path);

    if (v && !strncmp(v, "true", 4)) {
        *out = true;
        return 1;
    }
    if (v && !strncmp(v, "false", 5)) {
        *out = false;
        return 1;
    }
    return 0;
}

int fu_json_string(const char *json, const char *path, char *out, size_t len)
{
    const char *v = find(json, path);
    size_t o = 0;

    if (!v || *v != '"' || len == 0)
        return 0;
    for (v++; *v && *v != '"'; v++) {
        char c = *v;
        if (c == '\\' && v[1]) {
            v++;
            c = *v == 'n' ? ' ' : *v == 't' ? ' ' : *v;
            if (*v == 'u') { /* keep it simple: no unicode escapes */
                c = '?';
                for (int i = 0; i < 4 && v[1]; i++)
                    v++;
            }
        }
        if (o + 1 < len)
            out[o++] = c;
    }
    out[o] = '\0';
    return *v == '"';
}

void fu_json_escape(char *buf, size_t len, const char *s)
{
    size_t o = strlen(buf);

    if (o + 3 > len)
        return;
    buf[o++] = '"';
    for (; *s && o + 3 < len; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            buf[o++] = '\\';
            buf[o++] = (char)c;
        } else if (c < 0x20) {
            buf[o++] = ' ';
        } else {
            buf[o++] = (char)c;
        }
    }
    buf[o++] = '"';
    buf[o] = '\0';
}
