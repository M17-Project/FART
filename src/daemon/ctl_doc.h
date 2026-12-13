/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The documented output fields of the control socket as enumerators.
 * ctl.c prints a value only through macros that name one of them, so a
 * field without a row in ctl_fields.def does not compile.
 */
#ifndef FD_CTL_DOC_H
#define FD_CTL_DOC_H

#define CTL_SECTION(sec, doc)
#define CTL_TABLE(tab, doc)
enum {
#define CTL_F(sec, key, unit, doc) CTL_F_##sec##_##key,
#define CTL_C(tab, col, unit, doc)
#include "ctl_fields.def"
#undef CTL_F
#undef CTL_C
    CTL_F_COUNT
};
enum {
#define CTL_F(sec, key, unit, doc)
#define CTL_C(tab, col, unit, doc) CTL_C_##tab##_##col,
#include "ctl_fields.def"
#undef CTL_F
#undef CTL_C
    CTL_C_COUNT
};
#undef CTL_SECTION
#undef CTL_TABLE

#endif
