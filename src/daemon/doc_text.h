/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Help texts of fartd and fartctl: print a documentation string of a
 * .def table as lines of a given width. */
#ifndef FD_DOC_TEXT_H
#define FD_DOC_TEXT_H

#include <stdio.h>
#include <string.h>

/* Print text in lines of at most width columns. Every line starts with
 * indent spaces, the first one only when first is set (it follows a
 * label otherwise). */
static inline void doc_wrap(FILE *f, const char *text, int indent, int width,
                            int first)
{
    int col = indent;

    if (first)
        fprintf(f, "%*s", indent, "");
    while (*text) {
        size_t n = strcspn(text, " ");

        if (col > indent && col + 1 + (int)n > width) {
            fprintf(f, "\n%*s", indent, "");
            col = indent;
        } else if (col > indent) {
            fputc(' ', f);
            col++;
        }
        fwrite(text, 1, n, f);
        col += (int)n;
        text += n;
        text += strspn(text, " ");
    }
    fputc('\n', f);
}

/* One option of an OPT table: "  -c, --config FILE", then its text. */
static inline void doc_option(FILE *f, const char *sh, const char *lg,
                              const char *arg, const char *doc)
{
    char head[96];
    int n;

    if (sh[0] != '0')
        n = snprintf(head, sizeof(head), "  -%s, --%s%s%s", sh, lg,
                     arg[0] ? " " : "", arg);
    else
        n = snprintf(head, sizeof(head), "      --%s%s%s", lg,
                     arg[0] ? " " : "", arg);
    if (n > 25)
        fprintf(f, "%s\n", head);
    else
        fprintf(f, "%-26s", head);
    doc_wrap(f, doc, 26, 78, n > 25);
}

#endif
