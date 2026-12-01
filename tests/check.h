// SPDX-License-Identifier: GPL-3.0-or-later
// Tiny test helper: CHECK records a failure and continues.
#pragma once

#include <cstdio>

inline int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                         #cond);                                                 \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                                     \
    do {                                                                                   \
        const auto va = (a);                                                               \
        const auto vb = (b);                                                               \
        if (!(va == vb)) {                                                                 \
            std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s (%lld vs %lld)\n",       \
                         __FILE__, __LINE__, #a, #b, static_cast<long long>(va),           \
                         static_cast<long long>(vb));                                      \
            g_failures++;                                                                  \
        }                                                                                  \
    } while (0)

inline int test_result()
{
    if (g_failures)
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    return g_failures ? 1 : 0;
}
