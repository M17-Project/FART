/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FART_TEST_UTIL_H
#define FART_TEST_UTIL_H

#include <stdio.h>
#include <stdlib.h>

static int test_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                    #cond);                                             \
            test_failures++;                                            \
        }                                                               \
    } while (0)

#define CHECK_EQ(a, b)                                                  \
    do {                                                                \
        long long a_ = (long long)(a), b_ = (long long)(b);             \
        if (a_ != b_) {                                                 \
            fprintf(stderr, "FAIL %s:%d: %s = %lld, want %s = %lld\n",  \
                    __FILE__, __LINE__, #a, a_, #b, b_);                \
            test_failures++;                                            \
        }                                                               \
    } while (0)

#define RUN(fn)                                                         \
    do {                                                                \
        int before_ = test_failures;                                    \
        fn();                                                           \
        printf("%-34s %s\n", #fn, test_failures == before_ ? "ok"      \
                                                           : "FAILED"); \
    } while (0)

#define TEST_END() return test_failures ? EXIT_FAILURE : EXIT_SUCCESS

#endif
