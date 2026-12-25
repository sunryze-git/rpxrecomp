// Checks that count failures and go on.
#pragma once
#include <cstdio>

inline int g_failures;
#define CHECK(condition)                                                            \
    do {                                                                            \
        if (!(condition)) {                                                         \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
            g_failures++;                                                           \
        }                                                                           \
    } while (0)
