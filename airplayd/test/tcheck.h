/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Minimal check macros shared by the C host tests. */
#ifndef AP_TCHECK_H
#define AP_TCHECK_H
#include <stdio.h>
static int t_pass, t_fail;
#define CHECK(c, ...)                                                                                                              \
    do {                                                                                                                           \
        if (c)                                                                                                                     \
            t_pass++;                                                                                                              \
        else {                                                                                                                     \
            t_fail++;                                                                                                              \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                            \
            printf(__VA_ARGS__);                                                                                                   \
            printf("\n");                                                                                                          \
        }                                                                                                                          \
    } while (0)
#define T_DONE(name)                                                                                                               \
    do {                                                                                                                           \
        printf("%s: %d passed, %d failed\n", name, t_pass, t_fail);                                                                \
        return t_fail ? 1 : 0;                                                                                                     \
    } while (0)
#endif
