// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal timestamped logging to stderr.
#pragma once

#include <cstdint>
#include <cstdio>
#include <ctime>

namespace urdp {

inline uint64_t now_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

void log_prefix(const char* level);

// URDP_TRACE_LATENCY set: timestamps of the steps an input takes to the
// screen (input received, the picture changing at the capture), to set
// against a test application's own (tests/bench/apps/react.py)
bool trace_latency();

}  // namespace urdp

#define URDP_LOG(level, fmt, ...)                         \
    do {                                                  \
        urdp::log_prefix(level);                          \
        std::fprintf(stderr, fmt "\n", ##__VA_ARGS__);    \
    } while (0)

#define LOG_INFO(fmt, ...) URDP_LOG("info", fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...) URDP_LOG("warn", fmt, ##__VA_ARGS__)
#define LOG_ERR(fmt, ...) URDP_LOG("error", fmt, ##__VA_ARGS__)
