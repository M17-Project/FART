/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Minimal JSON reader for small status files: look up one value by a
 * dotted path of object keys ("battery.vbat_v"). No allocation.
 * Each getter returns 1 when the value exists and has the right type,
 * 0 when it is missing, null or of another type.
 */
#ifndef FU_JSON_H
#define FU_JSON_H

#include <stdbool.h>
#include <stddef.h>

int fu_json_number(const char *json, const char *path, double *out);
int fu_json_bool(const char *json, const char *path, bool *out);
int fu_json_string(const char *json, const char *path, char *out, size_t len);

/* Append s to buf as a JSON string literal (with quotes), escaped. */
void fu_json_escape(char *buf, size_t len, const char *s);

#endif
